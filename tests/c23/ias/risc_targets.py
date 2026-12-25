#!/usr/bin/env python3
"""AArch64/RV64 IAS target checks against GNU as.

The target paths are only exercised by the in-process assembler, so each case
feeds identical assembly to IAS (built here from the production sources) and to
the cross GNU assembler, then compares the produced ELF facts. Cases needing a
cross toolchain skip with 77 when it is absent.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile
from collections import Counter

ROOT = Path(__file__).resolve().parents[3]
IAS = ROOT / "tools" / "assemblair"
TARGETS = {
    "aarch64": {"triple": "aarch64-linux-gnu", "flag": 1 << 8,
                "gas": "aarch64-linux-gnu-as", "objcopy": "aarch64-linux-gnu-objcopy",
                "readelf": "aarch64-linux-gnu-readelf", "ld": "aarch64-linux-gnu-ld",
                "qemu": "qemu-aarch64", "gasflags": []},
    "rv64": {"triple": "riscv64-linux-gnu", "flag": 2 << 8,
             "gas": "riscv64-linux-gnu-as", "objcopy": "riscv64-linux-gnu-objcopy",
             "readelf": "riscv64-linux-gnu-readelf", "ld": "riscv64-linux-gnu-ld",
             "qemu": "qemu-riscv64",
             "gasflags": ["-march=rv64gc", "-mabi=lp64d"]},
}


def run(argv, **kw):
    return sp.run([str(x) for x in argv], check=True, **kw)


def build_ias(work):
    cc = os.environ.get("CC", "cc")
    srcs = [IAS / n for n in ("ias.c", "ias_cfi.c", "ias_dwarf.c", "ias_x64.c",
                             "x64_encode.c", "target_aarch64.c", "target_rv64.c",
                             "ias_elf.c")]
    (work / "ias_cli.c").write_text(
        '#include "ias.h"\n#include <stdlib.h>\n'
        "int main(int n,char **v){char e[512]={0};"
        "FILE *i=fopen(v[1],\"rb\"),*o=fopen(v[2],\"wb\");"
        "int r=air_ias_assemble(i,o,v[1],n>3?(unsigned)strtoul(v[3],0,0):0,e,sizeof e);"
        "fclose(i);if(fclose(o)&&!r)return 2;"
        "if(r)fprintf(stderr,\"ias: %s\\n\",e);return r?1:0;}\n")
    exe = work / "ias"
    run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", IAS,
         *srcs, work / "ias_cli.c", "-o", exe])
    return exe


def have(name):
    return shutil.which(name) is not None


def section_bytes(objcopy, obj, section, out):
    run([objcopy, "-O", "binary", "--only-section", section, obj, out])
    return out.read_bytes()


def align_relocs(readelf, obj):
    text = run([readelf, "-rW", obj], stdout=sp.PIPE, text=True).stdout
    out = []
    for line in text.splitlines():
        m = re.match(r"^([0-9a-f]+)\s+\S+\s+R_RISCV_ALIGN\s+.*?(\d+|0x[0-9a-f]+)$", line)
        if m:
            out.append((int(m.group(1), 16), int(m.group(2), 0)))
    return out


def relocs(readelf, obj):
    text = run([readelf, "-rW", obj], stdout=sp.PIPE, text=True).stdout
    out = []
    for line in text.splitlines():
        m = re.match(r"^([0-9a-f]+)\s+\S+\s+(\S+)\s+[0-9a-f]+\s+\S.*?\+\s*(\d+|0x[0-9a-f]+)\s*$", line)
        if m:
            out.append((int(m.group(1), 16), m.group(2), int(m.group(3), 0)))
    return out


def case_cross_diff(work, ias, target):
    t = TARGETS[target]
    asm = """.text
.globl a
a:
\t.byte 0x13,0x00,0x00,0x00
.data
b:
\t.quad a-b
"""
    src, ia, ga = work / (target + "-xd.s"), work / (target + "-xd-ias.o"), work / (target + "-xd-gas.o")
    src.write_text(asm)
    run([ias, src, ia, t["flag"]])
    run([t["gas"], *t["gasflags"], "-o", ga, src])
    ri, rg = relocs(t["readelf"], ia), relocs(t["readelf"], ga)
    expect = (["R_AARCH64_PREL64"] if target == "aarch64"
              else ["R_RISCV_ADD64", "R_RISCV_SUB64"])
    for who, rs in (("ias", ri), ("gas", rg)):
        if [r[1] for r in rs] != expect:
            raise AssertionError(f"{target} {who} relocations {rs}, expected {expect}")
        if any(r[0] != 0 for r in rs):
            raise AssertionError(f"{target} {who} relocation offset {rs}")
    if [r[2] for r in ri] != [r[2] for r in rg]:
        raise AssertionError(f"{target} addends differ: ias={ri} gas={rg}")
    if target == "rv64":
        run([t["ld"], "-e", "a", "-o", work / "xd-exe", ia])


def case_cfi(work, ias, target):
    t = TARGETS[target]
    if target == "aarch64":
        asm = """.text
.globl f
.type f,@function
f:
.cfi_startproc
\t.byte 0xc0,0x03,0x5f,0xd6
.cfi_endproc
.size f,.-f
"""
        expect = ["R_AARCH64_PREL32"]
    else:
        asm = """.text
.globl f
.type f,@function
f:
.cfi_startproc
\t.byte 0x67,0x80,0x00,0x00
.cfi_endproc
.size f,.-f
"""
        expect = ["R_RISCV_32_PCREL", "R_RISCV_ADD32", "R_RISCV_SUB32"]
    src, ia, ga = work / (target + "-cfi.s"), work / (target + "-cfi-ias.o"), work / (target + "-cfi-gas.o")
    src.write_text(asm)
    run([ias, src, ia, t["flag"]])
    run([t["gas"], *t["gasflags"], "-o", ga, src])
    bi = section_bytes(t["objcopy"], ia, ".eh_frame", work / (target + "-cfi-ias.bin"))
    bg = section_bytes(t["objcopy"], ga, ".eh_frame", work / (target + "-cfi-gas.bin"))
    if bi[:20] != bg[:20]:
        raise AssertionError(f"{target}: CIE differs: ias={bi[:20].hex()} gas={bg[:20].hex()}")
    if [r[1] for r in relocs(t["readelf"], ia)] != expect:
        raise AssertionError(f"{target}: IAS .eh_frame relocs {relocs(t['readelf'], ia)} != {expect}")
    exe = work / (target + "-cfi-exe")
    run([t["ld"], "-e", "f", "-o", exe, ia])
    dump = run([t["readelf"], "--debug-dump=frames", exe], stdout=sp.PIPE,
               text=True).stdout
    m = re.search(r"FDE cie=\S+ pc=([0-9a-f]+)\.\.([0-9a-f]+)", dump)
    if not m or int(m.group(2), 16) - int(m.group(1), 16) != 4:
        raise AssertionError(f"{target}: linked FDE range wrong:\n{dump}")


def case_narrow_data(work, ias, target):
    t = TARGETS[target]
    src = work / (target + "-narrow.s")
    obj = work / (target + "-narrow-ias.o")
    gasobj = work / (target + "-narrow-gas.o")
    # Enough trailing bytes that a wrong 4/8-byte relocation would fit.
    src.write_text(".data\n.byte ext\n.byte 0,0,0,0,0,0,0\n")
    pi = sp.run([ias, src, obj, str(t["flag"])], stdout=sp.PIPE, stderr=sp.PIPE)
    pg = sp.run([t["gas"], *t["gasflags"], "-o", gasobj, src], stdout=sp.PIPE, stderr=sp.PIPE)
    if pi.returncode == 0 or pg.returncode == 0:
        raise AssertionError(f"{target}: .byte symbol accepted (ias rc={pi.returncode} gas rc={pg.returncode})")
    if target == "rv64":
        src.write_text(".data\n.short ext\n.byte 0,0,0,0,0,0\n")
        pi = sp.run([ias, src, obj, str(t["flag"])], stdout=sp.PIPE, stderr=sp.PIPE)
        pg = sp.run([t["gas"], *t["gasflags"], "-o", gasobj, src], stdout=sp.PIPE, stderr=sp.PIPE)
        if pi.returncode == 0 or pg.returncode == 0:
            raise AssertionError(f"{target}: .short symbol accepted (ias rc={pi.returncode} gas rc={pg.returncode})")
    # Representable widths keep working and choose the target's own kinds.
    src.write_text(".data\n" + (".short ext\n" if target == "aarch64" else "") +
                   ".word ext\n.quad ext\n")
    run([ias, src, obj, t["flag"]])
    run([t["gas"], *t["gasflags"], "-o", gasobj, src])
    ri = [(r[0], r[1]) for r in relocs(t["readelf"], obj)]
    rg = [(r[0], r[1]) for r in relocs(t["readelf"], gasobj)]
    if ri != rg:
        raise AssertionError(f"{target}: wide data relocations differ: ias={ri} gas={rg}")


def relocs_by_section(readelf, obj):
    text = run([readelf, "-rW", obj], stdout=sp.PIPE, text=True).stdout
    out, cur = {}, None
    for line in text.splitlines():
        m = re.match(r"Relocation section '(\S+)'", line)
        if m:
            cur = out.setdefault(m.group(1), [])
            continue
        m = re.match(r"^([0-9a-f]+)\s+\S+\s+(\S+)\s+[0-9a-f]+\s+\S.*?\+\s*(\d+|0x[0-9a-f]+)\s*$", line)
        if m and cur is not None:
            cur.append((int(m.group(1), 16), m.group(2), int(m.group(3), 0)))
    return out


def case_debug(work, ias, target):
    t = TARGETS[target]
    insn = "0x1f,0x20,0x03,0xd5" if target == "aarch64" else "0x13,0x00,0x00,0x00"
    src = work / (target + "-dbg.s")
    src.write_text(f'.file 1 "x.c"\n.text\n.loc 1 1 0 view -0\n\t.byte {insn}\n')
    ia, ga = work / (target + "-dbg-ias.o"), work / (target + "-dbg-gas.o")
    run([ias, src, ia, t["flag"]])
    run([t["gas"], *t["gasflags"], "-o", ga, src])
    want64 = "R_AARCH64_ABS64" if target == "aarch64" else "R_RISCV_64"
    want32 = "R_AARCH64_ABS32" if target == "aarch64" else "R_RISCV_32"
    ri, rg = relocs_by_section(t["readelf"], ia), relocs_by_section(t["readelf"], ga)
    li, lg = ri.get(".rela.debug_line", []), rg.get(".rela.debug_line", [])
    if not li or li[0][1] != want64:
        raise AssertionError(f"{target}: IAS .debug_line relocs {li}, expected {want64}")
    if not lg or lg[0][1] != want64:
        raise AssertionError(f"{target}: GAS .debug_line relocs {lg}, expected {want64}")
    for sec, rs in ri.items():
        for off, ty, add in rs:
            if ty not in (want64, want32):
                raise AssertionError(f"{target}: {sec} has non-target relocation {ty} at {off:#x}")


def case_attributes(work, ias, target):
    t = TARGETS[target]
    insn = "0x1f,0x20,0x03,0xd5" if target == "aarch64" else "0x13,0x00,0x00,0x00"
    src = work / (target + "-attr.s")
    src.write_text(f".text\n.globl f\nf:\n\t.byte {insn}\n")
    ia, ga = work / (target + "-attr-ias.o"), work / (target + "-attr-gas.o")
    run([ias, src, ia, t["flag"]])
    run([t["gas"], *t["gasflags"], "-o", ga, src])
    si = run([t["readelf"], "-SW", ia], stdout=sp.PIPE, text=True).stdout
    sg = run([t["readelf"], "-SW", ga], stdout=sp.PIPE, text=True).stdout
    present_i = ".riscv.attributes" in si
    present_g = ".riscv.attributes" in sg
    if target == "aarch64":
        if present_i or present_g:
            raise AssertionError("aarch64 unexpectedly has .riscv.attributes")
        return
    if not (present_i and present_g):
        raise AssertionError(f"rv64 .riscv.attributes missing: ias={present_i} gas={present_g}")
    ai = section_bytes(t["objcopy"], ia, ".riscv.attributes", work / "attr-ias.bin")
    ag = section_bytes(t["objcopy"], ga, ".riscv.attributes", work / "attr-gas.bin")
    if ai != ag:
        raise AssertionError(f"rv64 attributes differ: ias={ai.hex()} gas={ag.hex()}")
    for obj in (ia, ga):
        out = run([t["readelf"], "-A", obj], stdout=sp.PIPE, text=True).stdout
        m = re.search(r'Tag_RISCV_arch: "([^"]+)"', out)
        if not m:
            raise AssertionError(f"rv64 arch attributes missing: {out}")
        parts = m.group(1).split("_")
        letters = {re.match(r"rv(?:32|64)([a-z])", parts[0]).group(1)}
        letters.update(p[0] for p in parts[1:] if p[:1].isalpha())
        if not set("imafdc") <= letters:
            raise AssertionError(f"rv64 arch attributes incomplete: {m.group(1)}")


def symbols(readelf, obj):
    sections = {}
    text = run([readelf, "-SW", obj], stdout=sp.PIPE, text=True).stdout
    for line in text.splitlines():
        m = re.match(r"\s*\[\s*(\d+)\]\s+(\S+)", line)
        if m:
            sections[m.group(1)] = m.group(2)
    out = []
    text = run([readelf, "-sW", obj], stdout=sp.PIPE, text=True).stdout
    for line in text.splitlines():
        m = re.match(r"\s*(\d+):\s+([0-9a-f]+)\s+(\d+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s*(.*)$", line)
        if not m:
            continue
        num, value, size, typ, bind, vis, ndx, name = m.groups()
        out.append(dict(name=name, sec=sections.get(ndx, ndx), value=int(value, 16),
                        size=int(size), type=typ, bind=bind, vis=vis))
    return out


def case_symbols(work, ias, target):
    t = TARGETS[target]
    insn = "0x1f,0x20,0x03,0xd5" if target == "aarch64" else "0x13,0x00,0x00,0x00"
    src = work / (target + "-sym.s")
    src.write_text(f""".text
.globl f
.type f,@function
f:
\t.byte {insn}
.size f,.-f
.section .rodata
.type .Lobj,@object
.size .Lobj,3
.Lobj:
\t.byte 1,2,3
.section .note.GNU-stack,"",@progbits
""")
    ia, ga = work / (target + "-sym-ias.o"), work / (target + "-sym-gas.o")
    run([ias, src, ia, t["flag"]])
    run([t["gas"], *t["gasflags"], "-o", ga, src])

    def normalized(obj):
        out = []
        for s in symbols(t["readelf"], obj):
            if s["type"] == "STT_SECTION":
                out.append(("SECTION", s["sec"]))
            elif s["name"].startswith("$"):
                continue  # AArch64/RISC-V mapping symbols are not modeled
            elif s["bind"] == "STB_LOCAL" and (s["name"].startswith(".L") or
                                              (s["name"] and s["name"][0] == "\x01")):
                out.append(("LOCAL", s["sec"], s["value"], s["size"], s["type"]))
            else:
                out.append((s["name"], s["sec"], s["value"], s["size"],
                            s["bind"], s["type"], s["vis"]))
        return Counter(out)

    a, b = normalized(ia), normalized(ga)
    if a != b:
        raise AssertionError(f"{target}: symbols differ: ias-only={a - b} gas-only={b - a}")


def case_section_align(work, ias, target):
    t = TARGETS[target]
    insn = "0x1f,0x20,0x03,0xd5" if target == "aarch64" else "0x13,0x00,0x00,0x00"
    src = work / (target + "-sal.s")
    src.write_text(f".text\n\t.byte {insn}\n")
    ia, ga = work / (target + "-sal-ias.o"), work / (target + "-sal-gas.o")
    run([ias, src, ia, t["flag"]])
    run([t["gas"], *t["gasflags"], "-o", ga, src])

    def text_align(obj):
        out = run([t["readelf"], "-SW", obj], stdout=sp.PIPE, text=True).stdout
        for line in out.splitlines():
            m = re.search(r"\]\s+\.text\s+(.*)$", line)
            if m:
                return int(m.group(1).split()[-1])
        raise AssertionError(f"no .text in {obj}")

    if text_align(ia) != text_align(ga):
        raise AssertionError(f"{target}: .text alignment ias={text_align(ia)} gas={text_align(ga)}")


def case_padding(work, ias, target):
    t = TARGETS[target]
    if target == "aarch64":
        asm = """.text
.globl f
.type f,@function
f:
\t.byte 0x1f,0x20,0x03,0xd5
\t.p2align 4
\t.byte 0x1f,0x20,0x03,0xd5
.size f,.-f
"""
        # GAS pads the remainder with zeros and each 4-byte slot with a NOP.
        expect_align = []
    else:
        asm = """.option norvc
.text
.globl f
.type f,@function
f:
\t.byte 0x13,0x00,0x00,0x00
\t.p2align 3
\t.byte 0x13,0x00,0x00,0x00
\t.byte 0x13,0x00,0x00,0x00
.size f,.-f
"""
        # pad 4 => one 4-byte NOP, recorded as removable by the linker.
        expect_align = [(4, 4)]
    src, ia, ga = work / (target + ".s"), work / (target + "-ias.o"), work / (target + "-gas.o")
    src.write_text(asm)
    run([ias, src, ia, t["flag"]])
    run([t["gas"], *t["gasflags"], "-o", ga, src])
    bi = section_bytes(t["objcopy"], ia, ".text", work / (target + "-ias.bin"))
    bg = section_bytes(t["objcopy"], ga, ".text", work / (target + "-gas.bin"))
    if bi != bg:
        raise AssertionError(f"{target}: .text differs from GNU as: ias={bi.hex()} gas={bg.hex()}")
    if target == "rv64":
        ri = [(m[0], m[1]) for m in align_relocs(t["readelf"], ia)]
        rg = [(m[0], m[1]) for m in align_relocs(t["readelf"], ga)]
        if ri != expect_align or rg != expect_align:
            raise AssertionError(f"rv64 R_RISCV_ALIGN: ias={ri} gas={rg} expected={expect_align}")


def case_padding_qemu(work, ias, target):
    t = TARGETS[target]
    if not (have(t["ld"]) and have(t["qemu"])):
        print(f"skip qemu {target}: cross ld/qemu not installed")
        return
    if target == "aarch64":
        asm = """.text
.globl _start
_start:
\t.byte 0x40,0x05,0x80,0xd2
\t.p2align 4
\t.byte 0xa8,0x0b,0x80,0xd2
\t.byte 0x01,0x00,0x00,0xd4
"""
    else:
        asm = """.option norvc
.text
.globl _start
_start:
\t.byte 0x13,0x05,0xa0,0x02
\t.p2align 4
\t.byte 0x93,0x08,0xd0,0x05
\t.byte 0x73,0x00,0x00,0x00
"""
    src, obj, exe = work / (target + "-run.s"), work / (target + "-run.o"), work / (target + "-run")
    src.write_text(asm)
    run([ias, src, obj, t["flag"]])
    run([t["ld"], "-e", "_start", "-o", exe, obj])
    p = sp.run([t["qemu"], exe], stdout=sp.PIPE, stderr=sp.PIPE)
    if p.returncode != 42:
        raise AssertionError(f"{target}: padded code did not run to 42: rc={p.returncode} {p.stderr.decode(errors='replace')}")


CASES = {
    "padding": case_padding,
    "padding-qemu": case_padding_qemu,
    "cross-diff": case_cross_diff,
    "cfi": case_cfi,
    "narrow-data": case_narrow_data,
    "debug": case_debug,
    "attributes": case_attributes,
    "symbols": case_symbols,
    "section-align": case_section_align,
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="")
    args = ap.parse_args()
    needed = [TARGETS[t][k] for t in TARGETS for k in ("gas", "objcopy", "readelf")]
    if not all(have(x) for x in needed):
        missing = sorted({x for x in needed if not have(x)})
        print("skip: cross GNU binutils not installed: " + ", ".join(missing))
        return 77
    with tempfile.TemporaryDirectory() as d:
        work = Path(d)
        ias = build_ias(work)
        for name, case in CASES.items():
            if args.only and args.only != name:
                continue
            for target in TARGETS:
                case(work, ias, target)
                print(f"ok {name} {target}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
