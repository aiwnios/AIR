#!/usr/bin/env python3
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

EM_X86_64 = 62
EM_AARCH64 = 183
EM_RISCV = 243
EF_RISCV_FLOAT_ABI_DOUBLE = 0x4

SHT_PROGBITS = 1
SHT_SYMTAB = 2
SHT_RELA = 4
SHT_NOBITS = 8
SHT_REL = 9

SHF_WRITE = 0x1
SHF_ALLOC = 0x2
SHF_EXECINSTR = 0x4

STB_LOCAL = 0
STB_GLOBAL = 1
STT_NOTYPE = 0
STT_OBJECT = 1
STT_FUNC = 2
STV_DEFAULT = 0
SHN_UNDEF = 0

R_X86_64_PLT32 = 4
R_AARCH64_JUMP26 = 282
R_AARCH64_CALL26 = 283
R_RISCV_JAL = 17


def run(cmd, **kwargs):
    return subprocess.run(cmd, capture_output=True, text=True, **kwargs)


def run_bytes(cmd, input_bytes=None):
    return subprocess.run(cmd, input=input_bytes, capture_output=True)


def parse_elf64(data):
    assert len(data) >= 64, f"ELF file too small: {len(data)} bytes"
    assert data[:4] == b"\x7fELF", f"bad ELF magic: {data[:4]!r}"
    ei_class, ei_data, ei_version, ei_osabi, ei_abiversion = struct.unpack_from("<5B", data, 4)
    assert ei_class == 2, f"expected ELFCLASS64 (2), got {ei_class}"
    assert ei_data == 1, f"expected ELFDATA2LSB (1), got {ei_data}"
    assert ei_version == 1, f"expected EV_CURRENT (1), got {ei_version}"
    assert ei_osabi == 0, f"expected EI_OSABI=0, got {ei_osabi}"
    assert ei_abiversion == 0, f"expected EI_ABIVERSION=0, got {ei_abiversion}"

    (e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags,
     e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx) = struct.unpack_from(
        "<HHIQQQIHHHHHH", data, 16
    )
    assert e_type == 1, f"expected ET_REL (1), got {e_type}"
    assert e_version == 1, f"expected e_version=1, got {e_version}"
    assert e_ehsize == 64, f"expected e_ehsize=64, got {e_ehsize}"
    assert e_shentsize == 64, f"expected e_shentsize=64, got {e_shentsize}"
    assert e_shoff + e_shnum * e_shentsize <= len(data), "section header table out of bounds"

    shdrs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        fields = struct.unpack_from("<IIQQQQIIQQ", data, off)
        shdrs.append({
            "index": i,
            "sh_name": fields[0],
            "sh_type": fields[1],
            "sh_flags": fields[2],
            "sh_addr": fields[3],
            "sh_offset": fields[4],
            "sh_size": fields[5],
            "sh_link": fields[6],
            "sh_info": fields[7],
            "sh_addralign": fields[8],
            "sh_entsize": fields[9],
        })

    shstr = shdrs[e_shstrndx]
    shstr_bytes = data[shstr["sh_offset"]:shstr["sh_offset"] + shstr["sh_size"]]

    def cstr(blob, offset):
        end = blob.index(b"\x00", offset)
        return blob[offset:end].decode("utf-8")

    sections = {}
    for sh in shdrs:
        sh["name"] = cstr(shstr_bytes, sh["sh_name"])
        if sh["sh_type"] == SHT_NOBITS:
            sh["data"] = b""
        else:
            sh["data"] = data[sh["sh_offset"]:sh["sh_offset"] + sh["sh_size"]]
        sections[sh["name"]] = sh

    syms = []
    if ".symtab" in sections and ".strtab" in sections:
        symtab = sections[".symtab"]
        strtab = sections[".strtab"]["data"]
        assert symtab["sh_entsize"] == 24
        count = symtab["sh_size"] // 24
        for i in range(count):
            off = symtab["sh_offset"] + i * 24
            st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from(
                "<IBBHQQ", data, off
            )
            syms.append({
                "index": i,
                "name": cstr(strtab, st_name),
                "bind": st_info >> 4,
                "type": st_info & 0xF,
                "visibility": st_other & 0x3,
                "shndx": st_shndx,
                "value": st_value,
                "size": st_size,
            })

    relas = []
    if ".rela.text" in sections:
        rela_sec = sections[".rela.text"]
        assert rela_sec["sh_type"] == SHT_RELA
        assert rela_sec["sh_entsize"] == 24
        count = rela_sec["sh_size"] // 24
        for i in range(count):
            off = rela_sec["sh_offset"] + i * 24
            r_offset, r_info, r_addend = struct.unpack_from("<QQq", data, off)
            r_sym = r_info >> 32
            r_type = r_info & 0xFFFFFFFF
            sym_name = syms[r_sym]["name"] if r_sym < len(syms) else ""
            relas.append({
                "r_offset": r_offset,
                "r_sym": r_sym,
                "r_type": r_type,
                "r_addend": r_addend,
                "sym_name": sym_name,
            })

    return {
        "machine": e_machine,
        "flags": e_flags,
        "shdrs": shdrs,
        "sections": sections,
        "symbols": syms,
        "relas": relas,
    }


def assemble_elf(tool, target, src_text, tmp, name, export_sym=None, extern_syms=None):
    src = tmp / name
    src.write_bytes(src_text.encode("utf-8"))
    out = tmp / (name + ".o")
    cmd = [tool, target, str(src), "--elf", "-o", str(out)]
    if export_sym is not None:
        cmd.extend(["--export", export_sym])
    if extern_syms:
        for es in extern_syms:
            cmd.extend(["--extern", es])
    r = run(cmd)
    return r, src, out


def verify_readelf_relocs(obj_path, expected):
    if not shutil.which("readelf"):
        return
    r = run(["readelf", "-WhSsr", str(obj_path)])
    assert r.returncode == 0, f"readelf failed on {obj_path}: {r.stderr}"
    assert "ELF64" in r.stdout
    assert "REL (Relocatable file)" in r.stdout
    assert ".rela.text" in r.stdout, f"missing .rela.text in readelf output:\n{r.stdout}"
    for r_offset, r_type_name, sym_name, r_addend in expected:
        off_hex = f"{r_offset:016x}"
        add_str = f"+ {r_addend:x}" if r_addend >= 0 else f"- {-r_addend:x}"
        pattern = (
            rf"^{off_hex}\s+[0-9a-f]+\s+{re.escape(r_type_name)}\s+"
            rf"[0-9a-f]+\s+{re.escape(sym_name)}\s+{re.escape(add_str)}\s*$"
        )
        assert re.search(pattern, r.stdout, re.MULTILINE), (
            f"missing relocation ({off_hex}, {r_type_name}, {sym_name}, {add_str}) "
            f"in readelf output:\n{r.stdout}"
        )


def assemble_raw(tool, target, src_text, tmp, name):
    src = tmp / name
    src.write_bytes(src_text.encode("utf-8"))
    out = tmp / (name + ".bin")
    r = run([tool, target, str(src), "-o", str(out)])
    return r, src, out


def verify_readelf_basic(obj_path, expected_machine, expected_align, expected_flags):
    if not shutil.which("readelf"):
        return
    r = run(["readelf", "-WhSsr", str(obj_path)])
    assert r.returncode == 0, f"readelf failed on {obj_path}: {r.stderr}"
    assert "ELF64" in r.stdout
    assert "REL (Relocatable file)" in r.stdout
    assert "There are no relocations in this file." in r.stdout
    assert ".text" in r.stdout
    assert ".note.GNU-stack" in r.stdout
    assert ".symtab" in r.stdout
    assert ".strtab" in r.stdout
    assert ".shstrtab" in r.stdout


def test_headers_and_raw_match(tool, tmp):
    cases = [
        ("att", EM_X86_64, 16, 0, """\
helper:
    ret
entry:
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
"""),
        ("holyc", EM_X86_64, 16, 0, """\
helper:
    RET
entry:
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
"""),
        ("aarch64", EM_AARCH64, 4, 0, """\
helper:
    ret
entry:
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
"""),
        ("rv64", EM_RISCV, 4, EF_RISCV_FLOAT_ABI_DOUBLE, """\
helper:
    ret
entry:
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
"""),
    ]

    for target, machine, align, flags, src in cases:
        r_raw, _, raw_path = assemble_raw(tool, target, src, tmp, f"raw_{target}.s")
        assert r_raw.returncode == 0, f"{target} raw failed: {r_raw.stderr}"
        raw_bytes = raw_path.read_bytes()

        r_elf, _, elf_path = assemble_elf(tool, target, src, tmp, f"elf_{target}.s", export_sym="entry")
        assert r_elf.returncode == 0, f"{target} elf failed: {r_elf.stderr}"
        elf_bytes = elf_path.read_bytes()
        elf = parse_elf64(elf_bytes)

        assert elf["machine"] == machine, f"{target}: machine {elf['machine']} != {machine}"
        assert elf["flags"] == flags, f"{target}: flags {elf['flags']:#x} != {flags:#x}"
        for sh in elf["shdrs"]:
            assert sh["sh_type"] not in (SHT_RELA, SHT_REL), f"{target}: unexpected reloc section"

        text = elf["sections"][".text"]
        assert text["sh_type"] == SHT_PROGBITS
        assert text["sh_flags"] == (SHF_ALLOC | SHF_EXECINSTR)
        assert text["sh_addralign"] == align
        assert text["data"] == raw_bytes, f"{target}: .text differs from raw binary"

        note = elf["sections"][".note.GNU-stack"]
        assert note["sh_type"] == SHT_PROGBITS
        assert note["sh_flags"] == 0

        for name in (".symtab", ".strtab", ".shstrtab"):
            assert name in elf["sections"], f"{target}: missing {name}"

        verify_readelf_basic(elf_path, machine, align, flags)

    print("PASS: ELF64 headers, sections, and raw byte equality across all 4 targets")


def test_symbols_and_empty(tool, tmp):
    src = """\
helper:
    nop
entry: alias:
    nop
    nop
"""
    # Without --export: all LOCAL NOTYPE, zero GLOBAL.
    r1, _, o1 = assemble_elf(tool, "rv64", src, tmp, "sym_local.s")
    assert r1.returncode == 0, r1.stderr
    e1 = parse_elf64(o1.read_bytes())
    by_name1 = {s["name"]: s for s in e1["symbols"] if s["name"]}
    assert set(by_name1.keys()) == {"helper", "entry", "alias"}
    for s in by_name1.values():
        assert s["bind"] == STB_LOCAL
        assert s["type"] == STT_NOTYPE
        assert s["shndx"] == e1["sections"][".text"]["index"]
    assert by_name1["helper"]["value"] == 0
    assert by_name1["entry"]["value"] == 4
    assert by_name1["alias"]["value"] == 4
    assert e1["sections"][".symtab"]["sh_info"] == len(e1["symbols"])

    # With --export entry (non-zero offset, aliased label).
    r2, _, o2 = assemble_elf(tool, "rv64", src, tmp, "sym_export.s", export_sym="entry")
    assert r2.returncode == 0, r2.stderr
    e2 = parse_elf64(o2.read_bytes())
    syms2 = e2["symbols"]
    saw_global = False
    first_global_idx = len(syms2)
    for idx, s in enumerate(syms2):
        if s["bind"] == STB_GLOBAL:
            if not saw_global:
                first_global_idx = idx
            saw_global = True
        else:
            assert not saw_global, "STB_LOCAL appeared after STB_GLOBAL"
    assert e2["sections"][".symtab"]["sh_info"] == first_global_idx

    by_name2 = {s["name"]: s for s in syms2 if s["name"]}
    assert by_name2["entry"]["bind"] == STB_GLOBAL
    assert by_name2["entry"]["type"] == STT_FUNC
    assert by_name2["entry"]["visibility"] == STV_DEFAULT
    assert by_name2["entry"]["value"] == 4
    assert by_name2["entry"]["size"] == 0
    assert by_name2["alias"]["bind"] == STB_LOCAL
    assert by_name2["alias"]["type"] == STT_NOTYPE
    assert by_name2["alias"]["value"] == 4
    assert by_name2["helper"]["bind"] == STB_LOCAL
    assert by_name2["helper"]["type"] == STT_NOTYPE
    assert by_name2["helper"]["value"] == 0

    # Offset-0 export.
    r3, _, o3 = assemble_elf(tool, "att", "entry:\n    ret\n", tmp, "sym_off0.s", export_sym="entry")
    assert r3.returncode == 0, r3.stderr
    e3 = parse_elf64(o3.read_bytes())
    by_name3 = {s["name"]: s for s in e3["symbols"] if s["name"]}
    assert by_name3["entry"]["bind"] == STB_GLOBAL
    assert by_name3["entry"]["type"] == STT_FUNC
    assert by_name3["entry"]["value"] == 0

    # Empty / comment-only source with --elf.
    r4, _, o4 = assemble_elf(tool, "att", "# comment only\n\n", tmp, "sym_empty.s")
    assert r4.returncode == 0, r4.stderr
    e4 = parse_elf64(o4.read_bytes())
    assert e4["sections"][".text"]["sh_size"] == 0

    print("PASS: symbol table conformance (local, export, non-zero offset, alias, empty)")


def test_determinism_and_cli_permutations(tool, tmp):
    src_text = "helper:\n    nop\nentry:\n    call helper\n    ret\n"
    src = tmp / "perm.s"
    src.write_text(src_text)

    outs = []
    cmds = [
        [tool, "att", str(src), "--elf", "--export", "entry", "-o"],
        [tool, "att", "--elf", "--export", "entry", str(src), "-o"],
        [tool, "att", "--export", "entry", str(src), "--elf", "-o"],
    ]
    for i, prefix in enumerate(cmds):
        out = tmp / f"perm_{i}.o"
        r = run(prefix + [str(out)])
        assert r.returncode == 0, r.stderr
        outs.append(out.read_bytes())

    # -o first
    out_first = tmp / "perm_ofirst.o"
    r = run([tool, "att", "-o", str(out_first), "--export", "entry", "--elf", str(src)])
    assert r.returncode == 0, r.stderr
    outs.append(out_first.read_bytes())

    # stdin
    out_stdin = tmp / "perm_stdin.o"
    rb = run_bytes([tool, "att", "-", "--elf", "--export", "entry", "-o", str(out_stdin)],
                   input_bytes=src_text.encode("utf-8"))
    assert rb.returncode == 0, rb.stderr
    outs.append(out_stdin.read_bytes())

    # Second identical run
    out_repeat = tmp / "perm_repeat.o"
    r = run([tool, "att", str(src), "--elf", "--export", "entry", "-o", str(out_repeat)])
    assert r.returncode == 0, r.stderr
    outs.append(out_repeat.read_bytes())

    for b in outs[1:]:
        assert b == outs[0], "CLI permutations / repeated runs were not byte-for-byte identical"

    print("PASS: determinism and CLI flag permutations (+ stdin)")


def test_disassembly(tool, tmp):
    dis = shutil.which("llvm-objdump") or shutil.which("objdump")
    if not dis:
        print("SKIP: disassembly check (no objdump/llvm-objdump)")
        return

    src_map = {
        "att": "entry:\n    movq $42, %rax\n    ret\n",
        "aarch64": "entry:\n    movz x0, #42\n    ret\n",
        "rv64": "entry:\n    addi a0, zero, 42\n    ret\n",
    }
    for target, src in src_map.items():
        r, _, obj = assemble_elf(tool, target, src, tmp, f"dis_{target}.s", export_sym="entry")
        assert r.returncode == 0, r.stderr
        cmd = [dis, "-d", str(obj)]
        rd = run(cmd)
        assert rd.returncode == 0, f"{dis} failed on {target}: {rd.stderr}"
        assert "entry" in rd.stdout, f"missing symbol entry in disassembly for {target}:\n{rd.stdout}"
        assert "ret" in rd.stdout, f"missing ret in disassembly for {target}:\n{rd.stdout}"

    print(f"PASS: disassembly check ({Path(dis).name})")


def test_link_exec_x64(tool, tmp):
    driver = tmp / "driver_x64.c"
    driver.write_text("""\
#include <stdint.h>
extern int64_t guest(int64_t x);
int main(void) {
    if (guest(0) != 45) return 1;
    if (guest(1) != 77) return 2;
    return 0;
}
""")
    variants = [
        ("att", "off0", """\
guest:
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
"""),
        ("att", "nonzero", """\
helper:
    ret
guest:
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
"""),
        ("holyc", "off0", """\
guest:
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
"""),
        ("holyc", "nonzero", """\
helper:
    RET
guest:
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
"""),
    ]

    link_modes = [
        ("gcc_pie", ["gcc", "-fPIE", "-pie"]),
        ("gcc_nopie", ["gcc", "-fno-pie", "-no-pie"]),
        ("clang_pie", ["clang", "-fPIE", "-pie"]),
        ("clang_nopie", ["clang", "-fno-pie", "-no-pie"]),
        ("clang_lld", ["clang", "-fuse-ld=lld", "-fPIE", "-pie"]),
    ]

    for target, tag, src in variants:
        r, _, obj = assemble_elf(tool, target, src, tmp, f"x64_{target}_{tag}.s", export_sym="guest")
        assert r.returncode == 0, f"x64 {target} {tag} failed: {r.stderr}"

        objs_to_test = [("direct", obj)]
        if shutil.which("ld"):
            partial = tmp / f"x64_{target}_{tag}_r.o"
            rl = run(["ld", "-r", str(obj), "-o", str(partial)])
            assert rl.returncode == 0, f"ld -r failed: {rl.stderr}"
            objs_to_test.append(("ld_r", partial))

        for otag, opath in objs_to_test:
            for lname, lcmd in link_modes:
                if not shutil.which(lcmd[0]):
                    continue
                exe = tmp / f"exe_{target}_{tag}_{otag}_{lname}"
                rc = run(lcmd + [str(driver), str(opath), "-o", str(exe)])
                assert rc.returncode == 0, f"{lname} ({otag}) failed: {rc.stderr}"
                rexe = run([str(exe)])
                assert rexe.returncode == 0, f"{exe.name} exited {rexe.returncode}"

    print("PASS: x86-64 linked execution (att/holyc, off0/nonzero, gcc/clang/lld/ld -r, PIE/no-PIE)")


def test_link_exec_aarch64(tool, tmp):
    if not (shutil.which("clang") and shutil.which("ld.lld") and shutil.which("qemu-aarch64")):
        print("SKIP: AArch64 linked execution (clang/ld.lld/qemu-aarch64 missing)")
        return

    driver = tmp / "driver_a64.c"
    driver.write_text("""\
extern long guest(long x);
static long exit_now(long code) {
    register long x0 __asm__("x0") = code;
    register long x8 __asm__("x8") = 93;
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
    __builtin_unreachable();
}
void _start(void) {
    if (guest(0) != 45) exit_now(1);
    if (guest(1) != 77) exit_now(2);
    exit_now(0);
}
""")
    driver_obj = tmp / "driver_a64.o"
    rc = run(["clang", "--target=aarch64-linux-gnu", "-ffreestanding", "-O2", "-c",
              str(driver), "-o", str(driver_obj)])
    assert rc.returncode == 0, f"aarch64 driver compile failed: {rc.stderr}"

    variants = [
        ("off0", """\
guest:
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
"""),
        ("nonzero", """\
helper:
    ret
guest:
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
"""),
    ]

    for tag, src in variants:
        r, _, obj = assemble_elf(tool, "aarch64", src, tmp, f"a64_{tag}.s", export_sym="guest")
        assert r.returncode == 0, f"aarch64 {tag} failed: {r.stderr}"
        exe = tmp / f"exe_a64_{tag}"
        rl = run(["ld.lld", "-static", str(driver_obj), str(obj), "-o", str(exe)])
        assert rl.returncode == 0, f"ld.lld aarch64 {tag} failed: {rl.stderr}"
        rq = run(["qemu-aarch64", str(exe)])
        assert rq.returncode == 0, f"qemu-aarch64 {tag} exited {rq.returncode}"

    print("PASS: AArch64 linked execution (off0/nonzero, ld.lld + qemu-aarch64)")


def test_link_exec_rv64(tool, tmp):
    if not shutil.which("qemu-riscv64"):
        print("SKIP: RV64 linked execution (qemu-riscv64 missing)")
        return

    variants = [
        ("off0", """\
guest:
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
"""),
        ("nonzero", """\
helper:
    ret
guest:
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
"""),
    ]

    driver_gnu = tmp / "driver_rv64_gnu.c"
    driver_gnu.write_text("""\
extern long guest(long x);
int main(void) {
    if (guest(0) != 45) return 1;
    if (guest(1) != 77) return 2;
    return 0;
}
""")

    driver_lld = tmp / "driver_rv64_lld.c"
    driver_lld.write_text("""\
extern long guest(long x);
static void exit_now(long code) {
    register long a0 __asm__("a0") = code;
    register long a7 __asm__("a7") = 93;
    __asm__ volatile("ecall" : : "r"(a0), "r"(a7) : "memory");
    __builtin_unreachable();
}
void _start(void) {
    if (guest(0) != 45) exit_now(1);
    if (guest(1) != 77) exit_now(2);
    exit_now(0);
}
""")

    ran = []
    for tag, src in variants:
        r, _, obj = assemble_elf(tool, "rv64", src, tmp, f"rv64_{tag}.s", export_sym="guest")
        assert r.returncode == 0, f"rv64 {tag} failed: {r.stderr}"

        if shutil.which("riscv64-linux-gnu-gcc"):
            exe = tmp / f"exe_rv64_{tag}_gnu"
            rc = run(["riscv64-linux-gnu-gcc", "-static", str(driver_gnu), str(obj), "-o", str(exe)])
            assert rc.returncode == 0, f"riscv64-linux-gnu-gcc {tag} failed: {rc.stderr}"
            rq = run(["qemu-riscv64", str(exe)])
            assert rq.returncode == 0, f"qemu-riscv64 gnu {tag} exited {rq.returncode}"
            if "gnu" not in ran:
                ran.append("gnu")

        if shutil.which("clang") and shutil.which("ld.lld"):
            exe = tmp / f"exe_rv64_{tag}_lld"
            rc = run(["clang", "--target=riscv64-linux-gnu", "-fuse-ld=lld", "-nostdlib",
                      "-static", "-ffreestanding", "-O2", str(driver_lld), str(obj), "-o", str(exe)])
            assert rc.returncode == 0, f"clang lld rv64 {tag} failed: {rc.stderr}"
            rq = run(["qemu-riscv64", str(exe)])
            assert rq.returncode == 0, f"qemu-riscv64 lld {tag} exited {rq.returncode}"
            if "lld" not in ran:
                ran.append("lld")

    print(f"PASS: RV64 linked execution (off0/nonzero, {'/'.join(ran)} + qemu-riscv64)")


def test_diagnostics_and_safety(tool, tmp):
    src = tmp / "ok.s"
    src.write_text("entry:\n    ret\n")

    sentinel = b"KEEP_ME_UNTOUCHED"

    # --export missing (both non-existent and pre-existing output)
    out_new = tmp / "should_not_exist.o"
    r = run([tool, "att", str(src), "--elf", "--export", "missing", "-o", str(out_new)])
    assert r.returncode != 0 and "missing" in r.stderr, (r.returncode, r.stderr)
    assert not out_new.exists(), "output file was created on failure"

    out_old = tmp / "keep.o"
    out_old.write_bytes(sentinel)
    r = run([tool, "att", str(src), "--elf", "--export", "missing", "-o", str(out_old)])
    assert r.returncode != 0 and "missing" in r.stderr, (r.returncode, r.stderr)
    assert out_old.read_bytes() == sentinel, "pre-existing output was modified on failure"

    # Invalid export names
    for bad in ("123bad", "."):
        r = run([tool, "att", str(src), "--elf", "--export", bad, "-o", str(out_old)])
        assert r.returncode != 0, f"expected failure for --export {bad}"
        assert out_old.read_bytes() == sentinel

    # CLI usage errors -> exit code 2
    bad_cli_cases = [
        [tool, "att", str(src), "--export", "entry", "-o", str(out_new)],
        [tool, "att", str(src), "--elf", "--elf", "-o", str(out_new)],
        [tool, "att", str(src), "--elf", "--export", "entry", "--export", "entry", "-o", str(out_new)],
        [tool, "att", str(src), "--elf", "-o", str(out_new), "-o", str(out_old)],
        [tool, "att", str(src), "--elf", "--unknown", "-o", str(out_new)],
        [tool, "att", str(src), "--elf"],
    ]
    for cmd in bad_cli_cases:
        r = run(cmd)
        assert r.returncode == 2, f"expected exit 2 for {cmd}, got {r.returncode}: {r.stderr}"

    # Source errors in --elf mode preserve output and include <file>:<line>:
    source_errors = [
        ("dir_pushsec.s", ".pushsection .text\nnop\n"),
        ("dir_globl.s", ".globl foo\nnop\n"),
        ("undef_lbl.s", "entry:\n    jmp nowhere\n"),
        ("dup_lbl.s", "dup:\n    nop\ndup:\n    ret\n"),
        ("plt_ref.s", "entry:\n    call ext@PLT\n"),
    ]
    for fname, text in source_errors:
        sp = tmp / fname
        sp.write_text(text)
        r = run([tool, "att", str(sp), "--elf", "-o", str(out_old)])
        assert r.returncode != 0, f"expected failure for {fname}"
        assert re.search(rf"{re.escape(str(sp))}:\d+:", r.stderr), (
            f"missing <file>:<line>: in stderr for {fname}: {r.stderr!r}"
        )
        assert out_old.read_bytes() == sentinel, f"output modified on {fname}"

    # Preserve raw mode & one-statement CLI smoke check
    r_one = run([tool, "holyc", "MOV RAX,[RDI+RSI*8]"])
    assert r_one.returncode == 0 and "488b04f7" in r_one.stdout
    raw_out = tmp / "smoke.bin"
    r_raw = run([tool, "att", str(src), "-o", str(raw_out)])
    assert r_raw.returncode == 0 and raw_out.read_bytes() == b"\xc3"

    print("PASS: diagnostics, exit codes, output safety, and CLI smoke checks")


def test_external_relocs_encoding_and_symmetry(tool, tmp):
    # 1. x86-64 ATT: call, jmp, je, jne, nonzero offset, nonzero symbol addend,
    #    repeated refs share one UND symbol, unreferenced extern omitted.
    att_body = """\
entry:
    nop
    call ext_fn
    call ext_fn+7
    jmp ext_fn
    je ext_fn
    jne ext_fn
    ret
"""
    att_dir = ".extern ext_fn\n.extern unused_ext\n" + att_body
    r_cli, _, o_cli = assemble_elf(tool, "att", att_body, tmp, "ext_att_cli.s",
                                   export_sym="entry", extern_syms=["ext_fn", "unused_ext"])
    r_dir, _, o_dir = assemble_elf(tool, "att", att_dir, tmp, "ext_att_dir.s",
                                   export_sym="entry")
    assert r_cli.returncode == 0, r_cli.stderr
    assert r_dir.returncode == 0, r_dir.stderr
    assert o_cli.read_bytes() == o_dir.read_bytes(), "att --extern vs .extern differ"

    # CLI flag permutation + stdin check for --extern
    o_perm = tmp / "ext_att_perm.o"
    rp = run([tool, "att", "--extern", "ext_fn", "-o", str(o_perm),
              "--extern", "unused_ext", "--export", "entry", "--elf",
              str(tmp / "ext_att_cli.s")])
    assert rp.returncode == 0, rp.stderr
    assert o_perm.read_bytes() == o_cli.read_bytes(), "att --extern flag permutation differs"

    o_stdin = tmp / "ext_att_stdin.o"
    rs = run_bytes([tool, "att", "-", "--elf", "--export", "entry",
                    "--extern", "ext_fn", "--extern", "unused_ext", "-o", str(o_stdin)],
                   input_bytes=att_body.encode("utf-8"))
    assert rs.returncode == 0, rs.stderr
    assert o_stdin.read_bytes() == o_cli.read_bytes(), "att --extern stdin differs"

    e = parse_elf64(o_cli.read_bytes())
    ext_syms = [s for s in e["symbols"] if s["name"] == "ext_fn"]
    assert len(ext_syms) == 1, f"expected 1 UND symbol for ext_fn, got {ext_syms}"
    assert ext_syms[0]["bind"] == STB_GLOBAL
    assert ext_syms[0]["type"] == STT_NOTYPE
    assert ext_syms[0]["shndx"] == SHN_UNDEF
    assert not any(s["name"] == "unused_ext" for s in e["symbols"]), "unreferenced extern emitted"

    # Offsets: nop(1), call(5 -> rel@2), call+7(5 -> rel@7), jmp(5 -> rel@12), je(6 -> rel@18), jne(6 -> rel@24)
    expected_att_relas = [
        (2, R_X86_64_PLT32, "ext_fn", -4),
        (7, R_X86_64_PLT32, "ext_fn", 3),
        (12, R_X86_64_PLT32, "ext_fn", -4),
        (18, R_X86_64_PLT32, "ext_fn", -4),
        (24, R_X86_64_PLT32, "ext_fn", -4),
    ]
    assert len(e["relas"]) == len(expected_att_relas), e["relas"]
    text = e["sections"][".text"]["data"]
    for got, (off, rtype, sname, addend) in zip(e["relas"], expected_att_relas):
        assert got["r_offset"] == off, (got, off)
        assert got["r_type"] == rtype, (got, rtype)
        assert got["sym_name"] == sname, (got, sname)
        assert got["r_addend"] == addend, (got, addend)
        assert got["r_sym"] == ext_syms[0]["index"]
        assert text[off:off + 4] == b"\x00\x00\x00\x00", f"non-zero placeholder at {off}"

    verify_readelf_relocs(o_cli, [
        (off, "R_X86_64_PLT32", sname, addend) for off, _, sname, addend in expected_att_relas
    ])

    # Unreferenced extern alone produces NO .rela.text and NO UND symbol
    r_un, _, o_un = assemble_elf(tool, "att", ".extern unused_ext\nentry:\n    ret\n",
                                 tmp, "ext_unused_only.s", export_sym="entry")
    assert r_un.returncode == 0, r_un.stderr
    e_un = parse_elf64(o_un.read_bytes())
    assert ".rela.text" not in e_un["sections"], "unexpected .rela.text for unused extern"
    assert not any(s["name"] == "unused_ext" for s in e_un["symbols"])

    # 2. x86-64 HolyC parity with --extern / .extern
    hc_body = """\
entry:
    NOP
    CALL ext_fn
    JMP ext_fn
    JE ext_fn
    JNE ext_fn
    RET
"""
    r_hc_cli, _, o_hc_cli = assemble_elf(tool, "holyc", hc_body, tmp, "ext_hc_cli.hc",
                                         export_sym="entry", extern_syms=["ext_fn"])
    r_hc_dir, _, o_hc_dir = assemble_elf(tool, "holyc", ".extern ext_fn\n" + hc_body,
                                         tmp, "ext_hc_dir.hc", export_sym="entry")
    assert r_hc_cli.returncode == 0 and r_hc_dir.returncode == 0
    assert o_hc_cli.read_bytes() == o_hc_dir.read_bytes()
    ehc = parse_elf64(o_hc_cli.read_bytes())
    assert [(r["r_offset"], r["r_type"], r["sym_name"], r["r_addend"]) for r in ehc["relas"]] == [
        (2, R_X86_64_PLT32, "ext_fn", -4),
        (7, R_X86_64_PLT32, "ext_fn", -4),
        (13, R_X86_64_PLT32, "ext_fn", -4),
        (19, R_X86_64_PLT32, "ext_fn", -4),
    ]

    # 3. AArch64: b (JUMP26, 0x14000000) and bl (CALL26, 0x94000000) at offset 0 and nonzero
    a64_body = """\
entry:
    bl ext_fn
    nop
    b ext_fn
"""
    r_a_cli, _, o_a_cli = assemble_elf(tool, "aarch64", a64_body, tmp, "ext_a64_cli.s",
                                       export_sym="entry", extern_syms=["ext_fn"])
    r_a_dir, _, o_a_dir = assemble_elf(tool, "aarch64", ".extern ext_fn\n" + a64_body,
                                       tmp, "ext_a64_dir.s", export_sym="entry")
    assert r_a_cli.returncode == 0 and r_a_dir.returncode == 0
    assert o_a_cli.read_bytes() == o_a_dir.read_bytes()
    ea = parse_elf64(o_a_cli.read_bytes())
    a_text = ea["sections"][".text"]["data"]
    assert struct.unpack_from("<I", a_text, 0)[0] == 0x94000000
    assert struct.unpack_from("<I", a_text, 8)[0] == 0x14000000
    assert [(r["r_offset"], r["r_type"], r["sym_name"], r["r_addend"]) for r in ea["relas"]] == [
        (0, R_AARCH64_CALL26, "ext_fn", 0),
        (8, R_AARCH64_JUMP26, "ext_fn", 0),
    ]
    verify_readelf_relocs(o_a_cli, [
        (0, "R_AARCH64_CALL26", "ext_fn", 0),
        (8, "R_AARCH64_JUMP26", "ext_fn", 0),
    ])

    # 4. RV64: jal ra (0x000000ef) and jal zero (0x0000006f) at offset 0 and nonzero
    rv_body = """\
entry:
    jal ra, ext_fn
    nop
    jal zero, ext_fn
"""
    r_r_cli, _, o_r_cli = assemble_elf(tool, "rv64", rv_body, tmp, "ext_rv_cli.s",
                                       export_sym="entry", extern_syms=["ext_fn"])
    r_r_dir, _, o_r_dir = assemble_elf(tool, "rv64", ".extern ext_fn\n" + rv_body,
                                       tmp, "ext_rv_dir.s", export_sym="entry")
    assert r_r_cli.returncode == 0 and r_r_dir.returncode == 0
    assert o_r_cli.read_bytes() == o_r_dir.read_bytes()
    er = parse_elf64(o_r_cli.read_bytes())
    r_text = er["sections"][".text"]["data"]
    assert struct.unpack_from("<I", r_text, 0)[0] == 0x000000ef
    assert struct.unpack_from("<I", r_text, 8)[0] == 0x0000006f
    assert [(r["r_offset"], r["r_type"], r["sym_name"], r["r_addend"]) for r in er["relas"]] == [
        (0, R_RISCV_JAL, "ext_fn", 0),
        (8, R_RISCV_JAL, "ext_fn", 0),
    ]
    verify_readelf_relocs(o_r_cli, [
        (0, "R_RISCV_JAL", "ext_fn", 0),
        (8, "R_RISCV_JAL", "ext_fn", 0),
    ])

    print("PASS: external relocations encoding, readelf verification, --extern/.extern symmetry")


def test_external_link_exec_x64(tool, tmp):
    driver = tmp / "ext_driver_x64.c"
    driver.write_text("""\
#include <stdint.h>
extern int64_t entry(int64_t a, int64_t b);
int main(void) {
    if (entry(10, 32) != 42) return 1;
    if (entry(100, -1) != 99) return 2;
    return 0;
}
""")
    c_callee = tmp / "ext_callee_x64.c"
    c_callee.write_text("""\
#include <stdint.h>
int64_t ext_add(int64_t a, int64_t b) { return a + b; }
int64_t ext_tail(int64_t x) { return x; }
""")
    c_callee_obj = tmp / "ext_callee_x64.o"
    rc = run(["gcc", "-c", str(c_callee), "-o", str(c_callee_obj)])
    assert rc.returncode == 0, rc.stderr

    # Separate Assemblair-emitted Object B with nonzero callee offsets
    asm_callee_src = """\
pad:
    nop
    nop
ext_add:
    movq %rdi, %rax
    addq %rsi, %rax
    ret
ext_tail:
    movq %rdi, %rax
    ret
"""
    r_b1, _, asm_callee_obj1 = assemble_elf(tool, "att", asm_callee_src, tmp,
                                            "ext_callee_b1.s", export_sym="ext_add")
    r_b2, _, asm_callee_obj2 = assemble_elf(tool, "att",
                                            "pad:\n    nop\next_tail:\n    movq %rdi, %rax\n    ret\n",
                                            tmp, "ext_callee_b2.s", export_sym="ext_tail")
    assert r_b1.returncode == 0 and r_b2.returncode == 0

    variants = [
        ("att", """\
.extern ext_add
.extern ext_tail
local_pad:
    ret
entry:
    call ext_add
    movq %rax, %rdi
    jmp ext_tail
"""),
        ("holyc", """\
.extern ext_add
.extern ext_tail
local_pad:
    RET
entry:
    CALL ext_add
    MOV RDI, RAX
    JMP ext_tail
"""),
    ]
    link_modes = [
        ("gcc_pie", ["gcc", "-fPIE", "-pie"]),
        ("gcc_nopie", ["gcc", "-fno-pie", "-no-pie"]),
        ("clang_pie", ["clang", "-fPIE", "-pie"]),
        ("clang_nopie", ["clang", "-fno-pie", "-no-pie"]),
        ("clang_lld", ["clang", "-fuse-ld=lld", "-fPIE", "-pie"]),
    ]

    for target, src in variants:
        r, _, obj_a = assemble_elf(tool, target, src, tmp, f"ext_a_{target}.s", export_sym="entry")
        assert r.returncode == 0, r.stderr

        callee_sets = [
            ("c_obj", [c_callee_obj]),
            ("asm_objs", [asm_callee_obj1, asm_callee_obj2]),
        ]
        for ctag, cobjs in callee_sets:
            # Test direct link and ld -r partial link
            link_inputs = [("direct", [obj_a] + cobjs)]
            if shutil.which("ld"):
                partial = tmp / f"ext_partial_{target}_{ctag}.o"
                rl = run(["ld", "-r", str(obj_a), "-o", str(partial)])
                assert rl.returncode == 0, rl.stderr
                link_inputs.append(("ld_r", [partial] + cobjs))
            for itag, iobjs in link_inputs:
                for lname, lcmd in link_modes:
                    if not shutil.which(lcmd[0]):
                        continue
                    exe = tmp / f"ext_exe_{target}_{ctag}_{itag}_{lname}"
                    rl = run(lcmd + [str(driver)] + [str(p) for p in iobjs] + ["-o", str(exe)])
                    assert rl.returncode == 0, f"{lname} {ctag} {itag} failed: {rl.stderr}"
                    rexe = run([str(exe)])
                    assert rexe.returncode == 0, f"{exe.name} exited {rexe.returncode}"

    print("PASS: x86-64 external cross-object linked execution (att/holyc, C/asm callees, ld -r, PIE/no-PIE)")


def test_external_link_exec_aarch64(tool, tmp):
    if not (shutil.which("clang") and shutil.which("ld.lld") and shutil.which("qemu-aarch64")):
        print("SKIP: AArch64 external linked execution (clang/ld.lld/qemu-aarch64 missing)")
        return

    driver = tmp / "ext_driver_a64.c"
    driver.write_text("""\
extern long entry(long a, long b);
static long exit_now(long code) {
    register long x0 __asm__("x0") = code;
    register long x8 __asm__("x8") = 93;
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
    __builtin_unreachable();
}
void _start(void) {
    if (entry(10, 32) != 42) exit_now(1);
    if (entry(100, -1) != 99) exit_now(2);
    exit_now(0);
}
""")
    driver_obj = tmp / "ext_driver_a64.o"
    rc = run(["clang", "--target=aarch64-linux-gnu", "-ffreestanding", "-O2", "-c",
              str(driver), "-o", str(driver_obj)])
    assert rc.returncode == 0, rc.stderr

    obj_a_src = """\
.extern ext_add
.extern ext_tail
local_pad:
    ret
entry:
    sub sp, sp, #16
    str x30, [sp]
    b do_call
do_call:
    bl ext_add
    ldr x30, [sp]
    add sp, sp, #16
    b ext_tail
"""
    obj_b1_src = """\
pad:
    nop
ext_add:
    add x0, x0, x1
    ret
"""
    obj_b2_src = """\
pad:
    nop
    nop
ext_tail:
    ret
"""
    ra, _, obj_a = assemble_elf(tool, "aarch64", obj_a_src, tmp, "ext_a64_a.s", export_sym="entry")
    rb1, _, obj_b1 = assemble_elf(tool, "aarch64", obj_b1_src, tmp, "ext_a64_b1.s", export_sym="ext_add")
    rb2, _, obj_b2 = assemble_elf(tool, "aarch64", obj_b2_src, tmp, "ext_a64_b2.s", export_sym="ext_tail")
    assert ra.returncode == 0 and rb1.returncode == 0 and rb2.returncode == 0

    exe = tmp / "ext_exe_a64"
    rl = run(["ld.lld", "-static", str(driver_obj), str(obj_a), str(obj_b1), str(obj_b2), "-o", str(exe)])
    assert rl.returncode == 0, f"ld.lld aarch64 ext failed: {rl.stderr}"
    rq = run(["qemu-aarch64", str(exe)])
    assert rq.returncode == 0, f"qemu-aarch64 ext exited {rq.returncode}"

    print("PASS: AArch64 external cross-object linked execution (ld.lld + qemu-aarch64)")


def test_external_link_exec_rv64(tool, tmp):
    if not shutil.which("qemu-riscv64"):
        print("SKIP: RV64 external linked execution (qemu-riscv64 missing)")
        return

    obj_a_src = """\
.extern ext_add
.extern ext_tail
local_pad:
    ret
entry:
    addi sp, sp, -16
    sd ra, 0(sp)
    beq zero, zero, do_call
do_call:
    jal ra, ext_add
    ld ra, 0(sp)
    addi sp, sp, 16
    jal zero, ext_tail
"""
    obj_b1_src = """\
pad:
    nop
ext_add:
    add a0, a0, a1
    ret
"""
    obj_b2_src = """\
pad:
    nop
    nop
ext_tail:
    ret
"""
    ra, _, obj_a = assemble_elf(tool, "rv64", obj_a_src, tmp, "ext_rv64_a.s", export_sym="entry")
    rb1, _, obj_b1 = assemble_elf(tool, "rv64", obj_b1_src, tmp, "ext_rv64_b1.s", export_sym="ext_add")
    rb2, _, obj_b2 = assemble_elf(tool, "rv64", obj_b2_src, tmp, "ext_rv64_b2.s", export_sym="ext_tail")
    assert ra.returncode == 0 and rb1.returncode == 0 and rb2.returncode == 0

    driver_gnu = tmp / "ext_driver_rv64_gnu.c"
    driver_gnu.write_text("""\
extern long entry(long a, long b);
int main(void) {
    if (entry(10, 32) != 42) return 1;
    if (entry(100, -1) != 99) return 2;
    return 0;
}
""")
    driver_lld = tmp / "ext_driver_rv64_lld.c"
    driver_lld.write_text("""\
extern long entry(long a, long b);
static void exit_now(long code) {
    register long a0 __asm__("a0") = code;
    register long a7 __asm__("a7") = 93;
    __asm__ volatile("ecall" : : "r"(a0), "r"(a7) : "memory");
    __builtin_unreachable();
}
void _start(void) {
    if (entry(10, 32) != 42) exit_now(1);
    if (entry(100, -1) != 99) exit_now(2);
    exit_now(0);
}
""")

    ran = []
    if shutil.which("riscv64-linux-gnu-gcc"):
        exe = tmp / "ext_exe_rv64_gnu"
        rc = run(["riscv64-linux-gnu-gcc", "-static", str(driver_gnu),
                  str(obj_a), str(obj_b1), str(obj_b2), "-o", str(exe)])
        assert rc.returncode == 0, f"riscv64-linux-gnu-gcc ext failed: {rc.stderr}"
        rq = run(["qemu-riscv64", str(exe)])
        assert rq.returncode == 0, f"qemu-riscv64 gnu ext exited {rq.returncode}"
        ran.append("gnu")

    if shutil.which("clang") and shutil.which("ld.lld"):
        exe = tmp / "ext_exe_rv64_lld"
        rc = run(["clang", "--target=riscv64-linux-gnu", "-fuse-ld=lld", "-nostdlib",
                  "-static", "-ffreestanding", "-O2", str(driver_lld),
                  str(obj_a), str(obj_b1), str(obj_b2), "-o", str(exe)])
        assert rc.returncode == 0, f"clang lld rv64 ext failed: {rc.stderr}"
        rq = run(["qemu-riscv64", str(exe)])
        assert rq.returncode == 0, f"qemu-riscv64 lld ext exited {rq.returncode}"
        ran.append("lld")

    # RV64 R_RISCV_JAL out-of-range (> 1 MiB) negative control
    far_src = tmp / "rv64_far.s"
    far_src.write_text(".text\n.globl ext_far\n.space 0x100004\next_far:\n    ret\n")
    far_obj = tmp / "rv64_far.o"
    r_caller, _, caller_obj = assemble_elf(tool, "rv64",
                                           ".extern ext_far\nentry:\n    jal ra, ext_far\n    ret\n",
                                           tmp, "rv64_far_caller.s", export_sym="entry")
    assert r_caller.returncode == 0, r_caller.stderr
    if shutil.which("riscv64-linux-gnu-gcc"):
        rc = run(["riscv64-linux-gnu-gcc", "-c", str(far_src), "-o", str(far_obj)])
        assert rc.returncode == 0, rc.stderr
        rl = run(["riscv64-linux-gnu-gcc", "-static", "-nostdlib", "-Wl,-e,entry",
                  str(caller_obj), str(far_obj), "-o", str(tmp / "rv64_far_gnu")])
        assert rl.returncode != 0, "expected GNU ld to reject out-of-range R_RISCV_JAL"
    elif shutil.which("clang") and shutil.which("ld.lld"):
        rc = run(["clang", "--target=riscv64-linux-gnu", "-c", str(far_src), "-o", str(far_obj)])
        assert rc.returncode == 0, rc.stderr
        rl = run(["ld.lld", "-static", "-e", "entry",
                  str(caller_obj), str(far_obj), "-o", str(tmp / "rv64_far_lld")])
        assert rl.returncode != 0, "expected ld.lld to reject out-of-range R_RISCV_JAL"

    print(f"PASS: RV64 external cross-object linked execution ({'/'.join(ran)} + qemu-riscv64) & >1 MiB JAL rejection")


def test_external_negative_controls(tool, tmp):
    sentinel = b"KEEP_EXT_UNTOUCHED"
    out_new = tmp / "ext_should_not_exist.o"
    out_old = tmp / "ext_keep.o"
    out_old.write_bytes(sentinel)

    # Unresolved at link time (x64, AArch64, RV64)
    r_x, _, o_x = assemble_elf(tool, "att", ".extern missing_ext\nentry:\n    call missing_ext\n    ret\n",
                               tmp, "unres_x64.s", export_sym="entry")
    assert r_x.returncode == 0, r_x.stderr
    rl = run(["gcc", "-nostdlib", "-e", "entry", str(o_x), "-o", str(tmp / "unres_x64")])
    assert rl.returncode != 0, "expected x64 link failure for unresolved extern"

    if shutil.which("ld.lld"):
        r_a, _, o_a = assemble_elf(tool, "aarch64", ".extern missing_ext\nentry:\n    bl missing_ext\n    ret\n",
                                   tmp, "unres_a64.s", export_sym="entry")
        assert r_a.returncode == 0, r_a.stderr
        rl = run(["ld.lld", "-static", "-e", "entry", str(o_a), "-o", str(tmp / "unres_a64")])
        assert rl.returncode != 0, "expected AArch64 link failure for unresolved extern"

    if shutil.which("riscv64-linux-gnu-ld"):
        r_r, _, o_r = assemble_elf(tool, "rv64", ".extern missing_ext\nentry:\n    jal ra, missing_ext\n    ret\n",
                                   tmp, "unres_rv64.s", export_sym="entry")
        assert r_r.returncode == 0, r_r.stderr
        rl = run(["riscv64-linux-gnu-ld", "-static", "-e", "entry", str(o_r), "-o", str(tmp / "unres_rv64")])
        assert rl.returncode != 0, "expected RV64 link failure for unresolved extern"

    # Undefined local label still fails assembly in --elf mode
    sp = tmp / "undef_local_elf.s"
    sp.write_text("entry:\n    call not_declared\n    ret\n")
    r = run([tool, "att", str(sp), "--elf", "-o", str(out_old)])
    assert r.returncode != 0 and out_old.read_bytes() == sentinel

    # Raw mode rejections
    sp_raw = tmp / "raw_ext.s"
    sp_raw.write_text("call ext\n")
    r = run([tool, "att", str(sp_raw), "--extern", "ext", "-o", str(out_new)])
    assert r.returncode == 2 and not out_new.exists()
    sp_raw_dir = tmp / "raw_ext_dir.s"
    sp_raw_dir.write_text(".extern ext\ncall ext\n")
    r = run([tool, "att", str(sp_raw_dir), "-o", str(out_old)])
    assert r.returncode != 0 and re.search(rf"{re.escape(str(sp_raw_dir))}:\d+:", r.stderr)
    assert out_old.read_bytes() == sentinel

    # Unsupported external forms must reach the target policy, not fail
    # earlier because the same extern was declared both on the CLI and in source.
    unsupported = [
        ("att", "unsup_movrip.s", ".extern ext\nmovq ext(%rip), %rax\n", [], "RIP-relative memory"),
        ("att", "unsup_learip.s", ".extern ext\nleaq ext(%rip), %rax\n", [], "RIP-relative memory"),
        ("holyc", "unsup_hc_movrip.hc", ".extern ext\nMOV RAX, [RIP+ext]\n", [], "RIP-relative memory"),
        ("att", "unsup_plt.s", "call ext@PLT\n", ["ext"], "@PLT relocation"),
        ("aarch64", "unsup_a64_beq.s", ".extern ext\nb.eq ext\n", [], "conditional branch relocation"),
        ("aarch64", "unsup_a64_cbz.s", ".extern ext\ncbz x0, ext\n", [], "conditional branch relocation"),
        ("rv64", "unsup_rv_beq.s", ".extern ext\nbeq a0, a1, ext\n", [], "conditional branch relocation"),
    ]
    for target, fname, text, cli_exts, reason in unsupported:
        sp = tmp / fname
        sp.write_text(text)
        cmd = [tool, target, str(sp), "--elf", "-o", str(out_old)]
        for es in cli_exts:
            cmd.extend(["--extern", es])
        r = run(cmd)
        assert r.returncode != 0 and reason in r.stderr, f"wrong failure for {fname}: {r.stderr}"
        assert out_old.read_bytes() == sentinel, f"output modified for {fname}"

    for target in ("s390x", "e2k"):
        r = run([tool, target, str(sp_raw_dir), "--elf", "--extern", "ext", "-o", str(out_old)])
        assert r.returncode == 2 and f"--elf is not supported for {target}" in r.stderr, r.stderr
        assert out_old.read_bytes() == sentinel, f"raw-only target {target} modified output"

    # Declaration errors
    decl_errors = [
        ("dup_cli.s", "entry:\n    call ext\n    ret\n", ["--extern", "ext", "--extern", "ext"]),
        ("dup_dir.s", ".extern ext\n.extern ext\nentry:\n    ret\n", []),
        ("dup_both.s", ".extern ext\nentry:\n    ret\n", ["--extern", "ext"]),
        ("conflict_lbl_ext.s", "foo:\n    ret\n.extern foo\n", []),
        ("conflict_ext_lbl.s", ".extern foo\nfoo:\n    ret\n", []),
        ("export_ext.s", ".extern ext\nentry:\n    call ext\n    ret\n", ["--export", "ext"]),
        ("bad_ext_num.s", ".extern 123bad\nentry:\n    ret\n", []),
        ("bad_ext_dot.s", ".extern .\nentry:\n    ret\n", []),
        ("bad_ext_missing.s", ".extern\nentry:\n    ret\n", []),
        ("bad_ext_trailing.s", ".extern ext extra\nentry:\n    ret\n", []),
        ("lbl_before_ext.s", "lbl: .extern ext\n", []),
        ("dir_pushsec_ext.s", ".pushsection .text\n.extern ext\n", []),
        ("dir_globl_ext.s", ".globl foo\n.extern ext\n", []),
    ]
    for fname, text, extra in decl_errors:
        sp = tmp / fname
        sp.write_text(text)
        r = run([tool, "att", str(sp), "--elf"] + extra + ["-o", str(out_old)])
        assert r.returncode != 0, f"expected failure for {fname}"
        assert out_old.read_bytes() == sentinel, f"output modified for {fname}"

    print("PASS: external negative controls (unresolved link, raw mode, unsupported forms, declaration errors)")


def test_sections_data_align_readelf(tool, tmp):
    targets = [
        ("att", EM_X86_64, 0, "nop", "ret", "call ext_fn", b"\x90", R_X86_64_PLT32, -4, 16),
        ("holyc", EM_X86_64, 0, "NOP", "RET", "CALL ext_fn", b"\x90", R_X86_64_PLT32, -4, 16),
        ("aarch64", EM_AARCH64, 0, "nop", "ret", "bl ext_fn", b"\x1f\x20\x03\xd5", R_AARCH64_CALL26, 0, 4),
        ("rv64", EM_RISCV, EF_RISCV_FLOAT_ABI_DOUBLE, "nop", "ret", "jal ra, ext_fn", b"\x13\x00\x00\x00", R_RISCV_JAL, 0, 4),
    ]

    for target, machine, flags, nop_ins, ret_ins, call_ext, nop_bytes, exp_rtype, exp_add, min_text_align in targets:
        # 1. Verify .text-only object omits .rodata/.data/.bss
        r_to, _, o_to = assemble_elf(tool, target, f"entry:\n    {ret_ins}\n",
                                     tmp, f"textonly_{target}.s", export_sym="entry")
        assert r_to.returncode == 0, r_to.stderr
        e_to = parse_elf64(o_to.read_bytes())
        for absent in (".rodata", ".data", ".bss"):
            assert absent not in e_to["sections"], f"{target}: unexpected {absent} in .text-only object"

        # 2. Multi-section object exercising shorthand + .section forms, switching back and forth,
        #    all integer widths + boundary values, .zero/.space/.skip, .balign/.p2align,
        #    65536-byte .bss (SHT_NOBITS), local + external branch relocations.
        src = f"""\
.extern ext_fn
.section .text,"ax",@progbits
entry:
    {nop_ins}
    .balign 16
after_align:
    {call_ext}
    {ret_ins}
.rodata
ro_b:
    .byte -128, 255, -0
.section .rodata,"a",%progbits
    .p2align 3, 0xaa
ro_q:
    .quad -9223372036854775808, 0xffffffffffffffff
ro_s:
    .2byte -32768, 65535
    .short 0x1234
    .4byte -2147483648, 0xffffffff
    .long 0x01020304
    .int -1
    .zero 4
    .space 3, 0x55
    .skip 2
.data
rw_head:
    .8byte 0x1122334455667788
.text
.section .text,"ax",%progbits
    .p2align 5
tail_fn:
    {ret_ins}
.section .data,"aw",@progbits
    .balign 16, 0xee
rw_tail:
    .byte 1, 2, 3
    .space 5, 0x77
.bss
bss_head:
    .zero 16
.section .bss,"aw",%nobits
    .balign 64
bss_big:
    .space 65536
    .skip 4, 0
    .p2align 7, 0
bss_end:
"""
        r1, _, o1 = assemble_elf(tool, target, src, tmp, f"multisec_{target}.s", export_sym="entry")
        assert r1.returncode == 0, f"{target} multisec failed: {r1.stderr}"
        r2, _, o2 = assemble_elf(tool, target, src, tmp, f"multisec2_{target}.s", export_sym="entry")
        assert r2.returncode == 0, r2.stderr
        b1 = o1.read_bytes()
        assert b1 == o2.read_bytes(), f"{target}: multi-section ELF output not deterministic"
        assert len(b1) < 4096, f"{target}: expected < 4096 bytes with 65536-byte .bss, got {len(b1)}"

        elf = parse_elf64(b1)
        assert elf["machine"] == machine
        assert elf["flags"] == flags

        sec_text = elf["sections"][".text"]
        sec_ro = elf["sections"][".rodata"]
        sec_rw = elf["sections"][".data"]
        sec_bss = elf["sections"][".bss"]

        assert sec_text["sh_type"] == SHT_PROGBITS
        assert sec_text["sh_flags"] == (SHF_ALLOC | SHF_EXECINSTR)
        assert sec_text["sh_addralign"] == max(32, min_text_align)

        # Verify NOP padding in .text from offset len(nop_bytes) to 16
        pad_start = len(nop_bytes)
        expected_pad = nop_bytes * ((16 - pad_start) // len(nop_bytes))
        assert sec_text["data"][pad_start:16] == expected_pad, (
            f"{target}: unexpected .text NOP padding: {sec_text['data'][pad_start:16].hex()}"
        )

        # Verify exact little-endian bytes in .rodata
        assert sec_ro["sh_type"] == SHT_PROGBITS
        assert sec_ro["sh_flags"] == SHF_ALLOC
        assert sec_ro["sh_addralign"] == 8
        expected_ro = (
            struct.pack("<BBB", 0x80, 0xff, 0x00) +
            (b"\xaa" * 5) +
            struct.pack("<QQ", 0x8000000000000000, 0xffffffffffffffff) +
            struct.pack("<HHH", 0x8000, 0xffff, 0x1234) +
            struct.pack("<IIIi", 0x80000000, 0xffffffff, 0x01020304, -1) +
            (b"\x00" * 4) +
            (b"\x55" * 3) +
            (b"\x00" * 2)
        )
        assert sec_ro["data"] == expected_ro, f"{target}: .rodata mismatch:\n got: {sec_ro['data'].hex()}\n exp: {expected_ro.hex()}"

        # Verify exact little-endian bytes in .data
        assert sec_rw["sh_type"] == SHT_PROGBITS
        assert sec_rw["sh_flags"] == (SHF_ALLOC | SHF_WRITE)
        assert sec_rw["sh_addralign"] == 16
        expected_rw = (
            struct.pack("<Q", 0x1122334455667788) +
            (b"\xee" * 8) +
            bytes([1, 2, 3]) +
            (b"\x77" * 5)
        )
        assert sec_rw["data"] == expected_rw, f"{target}: .data mismatch"

        # Verify .bss is SHT_NOBITS with zero file bytes and logical size/align
        assert sec_bss["sh_type"] == SHT_NOBITS
        assert sec_bss["sh_flags"] == (SHF_ALLOC | SHF_WRITE)
        assert sec_bss["sh_addralign"] == 128
        # 16 -> balign 64 -> 64 -> +65536 = 65600 -> +4 = 65604 -> p2align 7 (128) = 65664
        assert sec_bss["sh_size"] == 65664, f"{target}: .bss size {sec_bss['sh_size']}"
        assert sec_bss["data"] == b""

        # Verify relocation alongside .rodata/.data/.bss
        assert len(elf["relas"]) == 1
        rel = elf["relas"][0]
        assert rel["r_type"] == exp_rtype
        assert rel["sym_name"] == "ext_fn"
        assert rel["r_addend"] == exp_add

        # Verify symbols: implicit visibility, binding, types, section-relative values, sh_info
        syms = elf["symbols"]
        saw_global = False
        first_global = len(syms)
        for idx, s in enumerate(syms):
            if s["bind"] == STB_GLOBAL:
                if not saw_global:
                    first_global = idx
                saw_global = True
            else:
                assert not saw_global, f"{target}: STB_LOCAL after STB_GLOBAL"
        assert elf["sections"][".symtab"]["sh_info"] == first_global

        by_name = {s["name"]: s for s in syms if s["name"]}
        assert by_name["entry"]["bind"] == STB_GLOBAL
        assert by_name["entry"]["type"] == STT_FUNC
        assert by_name["entry"]["visibility"] == STV_DEFAULT
        assert by_name["entry"]["shndx"] == sec_text["index"]
        assert by_name["entry"]["value"] == 0
        assert by_name["entry"]["size"] == 0

        for lname, lsec, lval in [
            ("after_align", sec_text, 16),
            ("tail_fn", sec_text, 32),
            ("ro_b", sec_ro, 0),
            ("ro_q", sec_ro, 8),
            ("ro_s", sec_ro, 24),
            ("rw_head", sec_rw, 0),
            ("rw_tail", sec_rw, 16),
            ("bss_head", sec_bss, 0),
            ("bss_big", sec_bss, 64),
            ("bss_end", sec_bss, 65664),
        ]:
            assert by_name[lname]["bind"] == STB_LOCAL
            assert by_name[lname]["type"] == STT_NOTYPE
            assert by_name[lname]["visibility"] == STV_DEFAULT
            assert by_name[lname]["shndx"] == lsec["index"]
            assert by_name[lname]["value"] == lval
            assert by_name[lname]["size"] == 0

        # Verify --export on .rodata, .data, and .bss produces GLOBAL/OBJECT/DEFAULT
        for exp_name, exp_sec, exp_val in [
            ("ro_q", sec_ro, 8),
            ("rw_tail", sec_rw, 16),
            ("bss_big", sec_bss, 64),
        ]:
            rexp, _, oexp = assemble_elf(tool, target, src, tmp, f"exp_{target}_{exp_name}.s",
                                         export_sym=exp_name)
            assert rexp.returncode == 0, rexp.stderr
            eexp = parse_elf64(oexp.read_bytes())
            bexp = {s["name"]: s for s in eexp["symbols"] if s["name"]}
            assert bexp[exp_name]["bind"] == STB_GLOBAL
            assert bexp[exp_name]["type"] == STT_OBJECT
            assert bexp[exp_name]["visibility"] == STV_DEFAULT
            assert bexp[exp_name]["value"] == exp_val
            assert bexp[exp_name]["size"] == 0
            assert bexp[exp_name]["shndx"] == eexp["sections"][exp_sec["name"]]["index"]
            assert bexp["entry"]["bind"] == STB_LOCAL
            assert bexp["entry"]["type"] == STT_NOTYPE

        # Cross-check with readelf -WhSsr
        if shutil.which("readelf"):
            rr = run(["readelf", "-WhSsr", str(o1)])
            assert rr.returncode == 0, rr.stderr
            for tok in (".text", ".rodata", ".data", ".bss", "PROGBITS", "NOBITS", "AX", "WA", "FUNC", "entry", "bss_big", "ext_fn"):
                assert tok in rr.stdout, f"{target}: missing '{tok}' in readelf output:\n{rr.stdout}"

    print("PASS: multi-section data, zero-fill, alignment, .bss NOBITS, exports, and readelf checks (all 4 targets)")


def test_sections_negative_controls(tool, tmp):
    sentinel = b"KEEP_SEC_UNTOUCHED"
    out_old = tmp / "sec_keep.o"
    out_old.write_bytes(sentinel)
    out_new = tmp / "sec_should_not_exist.o"

    def expect_fail(target, fname, text):
        sp = tmp / fname
        sp.write_text(text)
        r1 = run([tool, target, str(sp), "--elf", "-o", str(out_old)])
        assert r1.returncode != 0, f"{fname} ({target}): expected failure on pre-existing output"
        assert re.search(rf"{re.escape(str(sp))}:\d+:", r1.stderr), (
            f"{fname} ({target}): missing <file>:<line>: in stderr:\n{r1.stderr}"
        )
        assert out_old.read_bytes() == sentinel, f"{fname} ({target}): clobbered pre-existing output"

        r2 = run([tool, target, str(sp), "--elf", "-o", str(out_new)])
        assert r2.returncode != 0, f"{fname} ({target}): expected failure on new output"
        assert not out_new.exists(), f"{fname} ({target}): created output on failure"

    # Unsupported directives
    unsup_dirs = [
        ".globl foo\n", ".global foo\n", ".local foo\n", ".weak foo\n",
        ".hidden foo\n", ".protected foo\n", ".internal foo\n",
        ".type foo,@function\n", ".size foo,4\n",
        ".word 1\n", ".align 4\n",
        '.ascii "hi"\n', '.asciz "hi"\n', '.string "hi"\n',
        ".pushsection .text\n", ".popsection\n", ".previous\n",
        ".comm foo,4\n", ".org 8\n", ".set a,1\n", ".equ a,1\n",
        ".reloc 0,R_X86_64_NONE,0\n", ".cfi_startproc\n",
    ]
    for i, d in enumerate(unsup_dirs):
        expect_fail("att", f"neg_dir_{i}.s", d)

    # Unsupported section specs
    bad_specs = [
        ".section .custom\n",
        ".section .rodata.str1.1\n",
        ".section .init_array\n",
        ".section .tdata\n",
        ".section .note.GNU-stack\n",
        '.section .rodata,"aw",@progbits\n',
        '.section .text,"a",@progbits\n',
        '.section .bss,"aw",@progbits\n',
        '.section .data,"aw",@nobits\n',
        '.section .rodata,"aMS",@progbits,1\n',
        '.section .rodata,"aa"\n',
        '.section .rodata,""\n',
        '.section .rodata,"a",@note\n',
        '.section .rodata,"a",progbits\n',
        ".text extra\n",
        "lbl: .data\n",
        "lbl: .section .rodata\n",
    ]
    for i, s in enumerate(bad_specs):
        expect_fail("att", f"neg_spec_{i}.s", s)

    # Unsupported / symbolic expressions
    bad_exprs = [
        ".data\n.quad foo\n",
        ".data\n.long foo+4\n",
        ".data\n.quad end-start\n",
        ".data\n.quad .\n",
        ".data\n.byte 1+2\n",
        ".data\n.byte 'A'\n",
        ".data\n.byte 077\n",
        ".data\n.byte 0b10\n",
        ".data\n.zero foo\n",
        ".data\n.balign foo\n",
        ".data\n.byte\n",
        ".data\n.byte 1,\n",
        ".data\n.byte ,1\n",
        ".data\n.byte 1,,2\n",
    ]
    for i, s in enumerate(bad_exprs):
        expect_fail("att", f"neg_expr_{i}.s", s)

    # Overflow / out-of-range
    bad_ranges = [
        ".data\n.byte 256\n",
        ".data\n.byte -129\n",
        ".data\n.2byte 65536\n",
        ".data\n.short -32769\n",
        ".data\n.4byte 4294967296\n",
        ".data\n.long -2147483649\n",
        ".data\n.8byte 18446744073709551616\n",
        ".data\n.quad -9223372036854775809\n",
        ".data\n.zero -1\n",
        ".data\n.zero 16777217\n",
        ".data\n.zero 16777216\n.byte 0\n",
        ".bss\n.zero 16777216\n.zero 1\n",
        ".data\n.space 4, 256\n",
        ".data\n.space 4, -1\n",
        ".bss\n.space 4, 1\n",
        ".bss\n.space 0, 1\n",
        ".data\n.balign 0\n",
        ".data\n.balign 3\n",
        ".data\n.balign -4\n",
        ".data\n.balign 8192\n",
        ".data\n.balign 8, 256\n",
        ".bss\n.balign 8, 1\n",
        ".data\n.balign 8, 0, 4\n",
        ".data\n.p2align -1\n",
        ".data\n.p2align 13\n",
        ".bss\n.p2align 2, 1\n",
    ]
    for i, s in enumerate(bad_ranges):
        expect_fail("att", f"neg_range_{i}.s", s)

    # Invalid section contents
    bad_contents = [
        ("att", ".rodata\nnop\n"),
        ("att", ".data\nnop\n"),
        ("att", ".bss\nnop\n"),
        ("att", ".bss\n.byte 0\n"),
        ("att", ".bss\n.byte 1\n"),
        ("att", ".bss\n.quad 0\n"),
        ("aarch64", ".byte 1\nnop\n"),
        ("rv64", ".byte 1\nnop\n"),
    ]
    for i, (tgt, s) in enumerate(bad_contents):
        expect_fail(tgt, f"neg_content_{i}.s", s)

    # Duplicate labels across sections and label/extern conflicts across sections
    expect_fail("att", "neg_dup_td.s", "dup:\nnop\n.data\ndup:\n.byte 0\n")
    expect_fail("att", "neg_dup_rb.s", ".rodata\ndup:\n.byte 0\n.bss\ndup:\n.zero 1\n")
    expect_fail("att", "neg_ext_data.s", ".extern sym\n.data\nsym:\n.quad 0\n")
    expect_fail("att", "neg_data_ext.s", ".data\nsym:\n.quad 0\n.extern sym\n")

    # Cross-section symbolic references from .text
    cross_refs = [
        ("att", ".rodata\nro_lbl:\n.quad 1\n.text\nmovq ro_lbl(%rip), %rax\n"),
        ("att", ".data\ndata_lbl:\n.quad 1\n.text\nleaq data_lbl(%rip), %rax\n"),
        ("att", ".data\ndata_lbl:\n.quad 1\n.text\njmp data_lbl\n"),
        ("att", ".bss\nbss_lbl:\n.zero 8\n.text\ncall bss_lbl\n"),
        ("holyc", ".data\ndata_lbl:\n.quad 1\n.text\nJMP data_lbl\n"),
        ("holyc", ".rodata\nro_lbl:\n.quad 1\n.text\nCALL ro_lbl\n"),
        ("aarch64", ".data\ndata_lbl:\n.quad 1\n.text\nb data_lbl\n"),
        ("aarch64", ".rodata\nro_lbl:\n.quad 1\n.text\nbl ro_lbl\n"),
        ("aarch64", ".bss\nbss_lbl:\n.zero 8\n.text\ncbz x0, bss_lbl\n"),
        ("rv64", ".data\ndata_lbl:\n.quad 1\n.text\njal ra, data_lbl\n"),
        ("rv64", ".rodata\nro_lbl:\n.quad 1\n.text\nbeq a0, a1, ro_lbl\n"),
    ]
    for i, (tgt, s) in enumerate(cross_refs):
        expect_fail(tgt, f"neg_xref_{i}.s", s)

    print("PASS: multi-section negative controls (directives, specs, exprs, ranges, contents, dups, xrefs)")


def test_sections_link_exec(tool, tmp):
    # 1. x86-64 (att and holyc): gcc PIE/-no-pie, clang, ld.lld, ld -r
    driver_x64 = tmp / "sec_driver_x64.c"
    driver_x64.write_text("""\
#include <stdint.h>
extern const uint64_t ro_const;
extern uint64_t rw_val;
extern uint8_t bss_buf[32];
extern int64_t entry(int64_t x);
int64_t ext_add3(int64_t x) { return x + 3; }
int main(void) {
    if (ro_const != 42) return 1;
    if (rw_val != 7) return 2;
    rw_val = 99;
    if (rw_val != 99) return 3;
    if (((uintptr_t)bss_buf & 15u) != 0) return 4;
    for (int i = 0; i < 32; ++i) {
        if (bss_buf[i] != 0) return 5;
        bss_buf[i] = (uint8_t)(i + 1);
    }
    if (bss_buf[31] != 32) return 6;
    if (entry(10) != 13) return 7;
    return 0;
}
""")

    x64_specs = [
        ("att", """\
.extern ext_add3
.text
entry:
    jmp ext_add3
.rodata
    .balign 8
    .quad 0x1111111111111111
local_ro:
    .byte 0xaa
.data
    .balign 8
local_rw:
    .quad 0x2222222222222222
    .zero 8
.bss
    .balign 16
local_bss:
    .zero 16
"""),
        ("holyc", """\
.extern ext_add3
.text
entry:
    JMP ext_add3
.rodata
    .balign 8
    .quad 0x1111111111111111
.data
    .balign 8
    .quad 0x2222222222222222
    .zero 8
.bss
    .balign 16
    .zero 16
"""),
    ]
    link_modes = [
        ("gcc_pie", ["gcc", "-fPIE", "-pie"]),
        ("gcc_nopie", ["gcc", "-fno-pie", "-no-pie"]),
        ("clang_pie", ["clang", "-fPIE", "-pie"]),
        ("clang_nopie", ["clang", "-fno-pie", "-no-pie"]),
        ("clang_lld", ["clang", "-fuse-ld=lld", "-fPIE", "-pie"]),
    ]

    for target, entry_src in x64_specs:
        r_e, _, o_entry = assemble_elf(tool, target, entry_src, tmp, f"sec_entry_{target}.s", export_sym="entry")
        r_ro, _, o_ro = assemble_elf(tool, target, ".rodata\n.balign 8\nro_const:\n.quad 42\n",
                                     tmp, f"sec_ro_{target}.s", export_sym="ro_const")
        r_rw, _, o_rw = assemble_elf(tool, target, ".data\n.balign 8\nrw_val:\n.quad 7\n.zero 8\n",
                                     tmp, f"sec_rw_{target}.s", export_sym="rw_val")
        r_bss, _, o_bss = assemble_elf(tool, target, ".bss\n.balign 16\nbss_buf:\n.zero 32\n",
                                       tmp, f"sec_bss_{target}.s", export_sym="bss_buf")
        assert all(r.returncode == 0 for r in (r_e, r_ro, r_rw, r_bss)), (r_e.stderr, r_ro.stderr, r_rw.stderr, r_bss.stderr)

        objs = [o_entry, o_ro, o_rw, o_bss]
        bundles = [("direct", objs)]
        if shutil.which("ld"):
            combined = tmp / f"sec_combined_{target}.o"
            rl = run(["ld", "-r"] + [str(p) for p in objs] + ["-o", str(combined)])
            assert rl.returncode == 0, f"ld -r failed: {rl.stderr}"
            bundles.append(("ld_r", [combined]))

        for btag, bobjs in bundles:
            for lname, lcmd in link_modes:
                if not shutil.which(lcmd[0]):
                    continue
                exe = tmp / f"sec_exe_{target}_{btag}_{lname}"
                rc = run(lcmd + [str(driver_x64)] + [str(p) for p in bobjs] + ["-o", str(exe)])
                assert rc.returncode == 0, f"{lname} ({btag}) failed: {rc.stderr}"
                rexe = run([str(exe)])
                assert rexe.returncode == 0, f"{exe.name} exited {rexe.returncode}"

    # 2. AArch64: clang --target=aarch64-linux-gnu + ld.lld -static + qemu-aarch64
    if shutil.which("clang") and shutil.which("ld.lld") and shutil.which("qemu-aarch64"):
        driver_a64 = tmp / "sec_driver_a64.c"
        driver_a64.write_text("""\
#include <stdint.h>
extern const uint64_t ro_const;
extern uint64_t rw_val;
extern uint8_t bss_buf[32];
extern long entry(long x);
long ext_add3(long x) { return x + 3; }
static void exit_now(long code) {
    register long x0 __asm__("x0") = code;
    register long x8 __asm__("x8") = 93;
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
    __builtin_unreachable();
}
void _start(void) {
    if (ro_const != 42) exit_now(1);
    if (rw_val != 7) exit_now(2);
    rw_val = 99;
    if (rw_val != 99) exit_now(3);
    if (((uintptr_t)bss_buf & 15u) != 0) exit_now(4);
    for (int i = 0; i < 32; ++i) {
        if (bss_buf[i] != 0) exit_now(5);
        bss_buf[i] = (uint8_t)(i + 1);
    }
    if (bss_buf[31] != 32) exit_now(6);
    if (entry(10) != 13) exit_now(7);
    exit_now(0);
}
""")
        driver_a64_obj = tmp / "sec_driver_a64.o"
        rc = run(["clang", "--target=aarch64-linux-gnu", "-ffreestanding", "-O2", "-c",
                  str(driver_a64), "-o", str(driver_a64_obj)])
        assert rc.returncode == 0, rc.stderr

        ra_e, _, oa_entry = assemble_elf(tool, "aarch64", """\
.extern ext_add3
.text
entry:
    b ext_add3
.rodata
    .balign 8
    .quad 0x1111111111111111
.data
    .balign 8
    .quad 0x2222222222222222
    .zero 8
.bss
    .balign 16
    .zero 16
""", tmp, "sec_entry_a64.s", export_sym="entry")
        ra_ro, _, oa_ro = assemble_elf(tool, "aarch64", ".rodata\n.balign 8\nro_const:\n.quad 42\n",
                                       tmp, "sec_ro_a64.s", export_sym="ro_const")
        ra_rw, _, oa_rw = assemble_elf(tool, "aarch64", ".data\n.balign 8\nrw_val:\n.quad 7\n.zero 8\n",
                                       tmp, "sec_rw_a64.s", export_sym="rw_val")
        ra_bss, _, oa_bss = assemble_elf(tool, "aarch64", ".bss\n.balign 16\nbss_buf:\n.zero 32\n",
                                         tmp, "sec_bss_a64.s", export_sym="bss_buf")
        assert all(r.returncode == 0 for r in (ra_e, ra_ro, ra_rw, ra_bss))

        exe_a64 = tmp / "sec_exe_a64"
        rl = run(["ld.lld", "-static", str(driver_a64_obj),
                  str(oa_entry), str(oa_ro), str(oa_rw), str(oa_bss), "-o", str(exe_a64)])
        assert rl.returncode == 0, f"ld.lld aarch64 sec failed: {rl.stderr}"
        rq = run(["qemu-aarch64", str(exe_a64)])
        assert rq.returncode == 0, f"qemu-aarch64 sec exited {rq.returncode}"

    # 3. RV64: riscv64-linux-gnu-gcc -static AND clang --target=riscv64-linux-gnu -fuse-ld=lld -nostdlib -static
    if shutil.which("qemu-riscv64"):
        rr_e, _, or_entry = assemble_elf(tool, "rv64", """\
.extern ext_add3
.text
entry:
    jal zero, ext_add3
.rodata
    .balign 8
    .quad 0x1111111111111111
.data
    .balign 8
    .quad 0x2222222222222222
    .zero 8
.bss
    .balign 16
    .zero 16
""", tmp, "sec_entry_rv64.s", export_sym="entry")
        rr_ro, _, or_ro = assemble_elf(tool, "rv64", ".rodata\n.balign 8\nro_const:\n.quad 42\n",
                                       tmp, "sec_ro_rv64.s", export_sym="ro_const")
        rr_rw, _, or_rw = assemble_elf(tool, "rv64", ".data\n.balign 8\nrw_val:\n.quad 7\n.zero 8\n",
                                       tmp, "sec_rw_rv64.s", export_sym="rw_val")
        rr_bss, _, or_bss = assemble_elf(tool, "rv64", ".bss\n.balign 16\nbss_buf:\n.zero 32\n",
                                         tmp, "sec_bss_rv64.s", export_sym="bss_buf")
        assert all(r.returncode == 0 for r in (rr_e, rr_ro, rr_rw, rr_bss))

        if shutil.which("riscv64-linux-gnu-gcc"):
            d_rv_gnu = tmp / "sec_driver_rv64_gnu.c"
            d_rv_gnu.write_text("""\
#include <stdint.h>
extern const uint64_t ro_const;
extern uint64_t rw_val;
extern uint8_t bss_buf[32];
extern long entry(long x);
long ext_add3(long x) { return x + 3; }
int main(void) {
    if (ro_const != 42) return 1;
    if (rw_val != 7) return 2;
    rw_val = 99;
    if (rw_val != 99) return 3;
    if (((uintptr_t)bss_buf & 15u) != 0) return 4;
    for (int i = 0; i < 32; ++i) {
        if (bss_buf[i] != 0) return 5;
        bss_buf[i] = (uint8_t)(i + 1);
    }
    if (bss_buf[31] != 32) return 6;
    if (entry(10) != 13) return 7;
    return 0;
}
""")
            exe_rv_gnu = tmp / "sec_exe_rv64_gnu"
            rc = run(["riscv64-linux-gnu-gcc", "-static", str(d_rv_gnu),
                      str(or_entry), str(or_ro), str(or_rw), str(or_bss), "-o", str(exe_rv_gnu)])
            assert rc.returncode == 0, f"riscv64-linux-gnu-gcc sec failed: {rc.stderr}"
            rq = run(["qemu-riscv64", str(exe_rv_gnu)])
            assert rq.returncode == 0, f"qemu-riscv64 gnu sec exited {rq.returncode}"

        if shutil.which("clang") and shutil.which("ld.lld"):
            d_rv_lld = tmp / "sec_driver_rv64_lld.c"
            d_rv_lld.write_text("""\
#include <stdint.h>
extern const uint64_t ro_const;
extern uint64_t rw_val;
extern uint8_t bss_buf[32];
extern long entry(long x);
long ext_add3(long x) { return x + 3; }
static void exit_now(long code) {
    register long a0 __asm__("a0") = code;
    register long a7 __asm__("a7") = 93;
    __asm__ volatile("ecall" : : "r"(a0), "r"(a7) : "memory");
    __builtin_unreachable();
}
void _start(void) {
    if (ro_const != 42) exit_now(1);
    if (rw_val != 7) exit_now(2);
    rw_val = 99;
    if (rw_val != 99) exit_now(3);
    if (((uintptr_t)bss_buf & 15u) != 0) exit_now(4);
    for (int i = 0; i < 32; ++i) {
        if (bss_buf[i] != 0) exit_now(5);
        bss_buf[i] = (uint8_t)(i + 1);
    }
    if (bss_buf[31] != 32) exit_now(6);
    if (entry(10) != 13) exit_now(7);
    exit_now(0);
}
""")
            exe_rv_lld = tmp / "sec_exe_rv64_lld"
            rc = run(["clang", "--target=riscv64-linux-gnu", "-fuse-ld=lld", "-nostdlib",
                      "-static", "-ffreestanding", "-O2", str(d_rv_lld),
                      str(or_entry), str(or_ro), str(or_rw), str(or_bss), "-o", str(exe_rv_lld)])
            assert rc.returncode == 0, f"clang lld rv64 sec failed: {rc.stderr}"
            rq = run(["qemu-riscv64", str(exe_rv_lld)])
            assert rq.returncode == 0, f"qemu-riscv64 lld sec exited {rq.returncode}"

    print("PASS: multi-section linked execution (x86-64 att/holyc, AArch64, RV64 gnu/lld)")


def test_holyc_local_rip_elf(tool, tmp):
    att_src = """\
entry:
    leaq data+4(%rip), %rax
    movq data(%rip), %rcx
    movl $0x12345678, data+4(%rip)
    ret
data:
    nop
    nop
"""
    hc_src = """\
entry:
    LEA RAX, [RIP+data+4]
    MOV RCX, [RIP+data]
    MOV U32 [RIP+data+4], 0x12345678
    RET
data:
    NOP
    NOP
"""
    r_att, _, o_att = assemble_elf(tool, "att", att_src, tmp, "local_rip_att.s", export_sym="entry")
    r_hc, _, o_hc = assemble_elf(tool, "holyc", hc_src, tmp, "local_rip_hc.hc", export_sym="entry")
    assert r_att.returncode == 0, r_att.stderr
    assert r_hc.returncode == 0, r_hc.stderr
    e_att = parse_elf64(o_att.read_bytes())
    e_hc = parse_elf64(o_hc.read_bytes())
    assert e_hc["relas"] == [] and e_att["relas"] == []
    assert e_hc["sections"][".text"]["data"] == e_att["sections"][".text"]["data"]
    print("PASS: HolyC local [RIP+label+addend] in --elf mode (zero relocs, matches att)")


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <assemblair>", file=sys.stderr)
        return 2
    tool = sys.argv[1]
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        test_headers_and_raw_match(tool, tmp)
        test_holyc_local_rip_elf(tool, tmp)
        test_symbols_and_empty(tool, tmp)
        test_determinism_and_cli_permutations(tool, tmp)
        test_disassembly(tool, tmp)
        test_link_exec_x64(tool, tmp)
        test_link_exec_aarch64(tool, tmp)
        test_link_exec_rv64(tool, tmp)
        test_diagnostics_and_safety(tool, tmp)
        test_external_relocs_encoding_and_symmetry(tool, tmp)
        test_external_link_exec_x64(tool, tmp)
        test_external_link_exec_aarch64(tool, tmp)
        test_external_link_exec_rv64(tool, tmp)
        test_external_negative_controls(tool, tmp)
        test_sections_data_align_readelf(tool, tmp)
        test_sections_negative_controls(tool, tmp)
        test_sections_link_exec(tool, tmp)
    print("test_elf.py: ALL PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
