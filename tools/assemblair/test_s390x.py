#!/usr/bin/env python3
"""SystemZ raw source: exact encodings, fixups, cross-assembler and QEMU checks."""
import os
from pathlib import Path
import random
import shutil
import subprocess as sp
import sys
import tempfile


GOLDEN = {
    "br %r14": "07fe", "bcr 8,%r7": "0787", "nopr %r0": "0700",
    "lgr %r2,%r2": "b9040022", "aghi %r15,-160": "a7fbff60",
    "lghi %r14,-32768": "a7e98000", "lghi %r2,32767": "a7297fff",
    "clgfi %r2,4294967295": "c22effffffff",
    "lay %r2,-524288(%r3,%r4)": "e32340008071",
    "lg %r2,524287(%r4)": "e3204fff7f04", "stg %r2,8(%r4)": "e32040080024",
    "stmg %r2,%r8,8(%r4)": "eb2840080024", "sllg %r2,%r3,63": "eb23003f000d",
    "j -65536": "a7f48000", "j 65534": "a7f47fff", "jg -4294967296": "c0f480000000",
    "jg 4294967294": "c0f47fffffff", "larl %r2,-2": "c020ffffffff",
    "brctg %r5,0": "a7570000", "brasl %r14,-4": "c0e5fffffffe",
}
CONTROL_GOLDEN = {
    "nopr": "0700", "bcr 0,%r15": "070f", "bcr 15,%r0": "07f0",
    "brc 0,0": "a7040000", "brc 15,65534": "a7f47fff",
    "brcl 0,-4294967296": "c00480000000", "brcl 15,4294967294": "c0f47fffffff",
    "jne -4": "a774fffe", "jgno 2": "c0e400000001",
}
CONTROL_NEGATIVE = (
    "bcr 0,", "bcr 15,%r16", "bcr 0,%f0", "nopr ,", "brc 8", "brc 8,65536",
    "brcl -1,0", "brcl 8,3", "brcl 16,0", "junknown 0", "svc 0",
)
RX_GOLDEN = {
    "la %r15,4095(%r12,%r3)": "41fc3fff",
    "l %r0,0(%r15,%r0)": "580f0000",
    "st %r2,4095(%r0,%r15)": "5020ffff",
    "la %r2,0": "41200000",
}
RX_NEGATIVE = ("l %r1,-1(%r2)", "st %r1,4096(%r2)", "la %r1,0(%r2,%r3,%r4)")
SCALAR_GOLDEN = {
    "lhi %r0,-32768": "a7088000",
    "lhi %r15,32767": "a7f87fff",
    "ahi %r15,-1": "a7faffff",
    "lcgr %r15,%r0": "b90300f0",
    "lcgr %r0,%r15": "b903000f",
}
SCALAR_NEGATIVE = ("lhi %r1,-32769", "ahi %r15,32768", "ahi %r2,undefined",
                   "lhi %f2,1", "ahi %r16,1", "lcgr %r0,%f1", "lcgr %r0,1")
PAIR_GOLDEN = {
    "dsgr %r0,%r15": "b90d000f", "dsgr %r14,%r0": "b90d00e0",
    "dlgr %r0,%r15": "b987000f", "dlgr %r14,%r0": "b98700e0",
}
ODD_PAIR = tuple(f"{mnemonic} %r{i},%r3" for mnemonic in ("dsgr", "dlgr")
                 for i in range(1, 16, 2))
PAIR_NEGATIVE = ODD_PAIR + (
    "dsgr %r16,%r0", "dlgr %r0,%r16", "dsgr %f2,%r3", "dlgr %r2,%f3",
    "dsgr %r0,1", "dlgr %r0,%r1,%r2",
)
MGRK_GOLDEN = {
    "mgrk %r0,%r15,%r1": "b9ec100f",
    "mgrk %r14,%r0,%r15": "b9ecf0e0",
}
MGRK_ODD = tuple(f"mgrk %r{i},%r3,%r5" for i in range(1, 16, 2))
MGRK_NEGATIVE = MGRK_ODD + (
    "mgrk %f2,%r3,%r5", "mgrk %r2,%f3,%r5", "mgrk %r2,%r3,%f5",
    "mgrk %r16,%r3,%r5", "mgrk %r2,%r16,%r5", "mgrk %r2,%r3,%r16",
    "mgrk %r2,%r3", "mgrk %r2,%r3,%r5,%r7", "mgrk %r2,%r3,5",
)
FPR_GOLDEN = {
    "ldr %f15,%f0": "28f0",
    "adbr %f15,%f0": "b31a00f0",
    "cdbr %f0,%f15": "b319000f",
    "mdbr %f2,%f6": "b31c0026",
    "ddbr %f4,%f4": "b31d0044",
    "sdbr %f0,%f0": "b31b0000",
    "ld %f15,4095(%r14,%r3)": "68fe3fff",
    "std %f0,0(%r0)": "60000000",
    "ldy %f15,-524288(%r0,%r15)": "edf0f0008065",
    "stdy %f0,524287(%r15,%r0)": "ed0f0fff7f67",
}
FPR_NEGATIVE = (
    "ldr %r0,%f1", "adbr %f0,%r1", "cdbr %f16,%f1", "ddbr %f00,%f1",
    "ld %r0,0(%r1)", "std %f0,0(%f1)", "stdy %f0,0(%r1,%f2)", "ldy %f0,0(%r1,%r2,%r3)",
    "ld %f1,-1(%r4)", "std %f1,4096(%r4)", "ldy %f1,-524289(%r4)", "stdy %f1,524288(%r4)",
    "ddbr %f0,%f1,1",
)

NEGATIVE = (
    "unknown %r2,%r3", "lgr %r16,%r1", "lgr %f2,%r1", "lgr %r1,%r2,",
    "lghi %r1,-32769", "lghi %r1,32768", "lgfi %r1,-2147483649",
    "agfi %r1,2147483648", "clgfi %r2,-1", "llilf %r1,4294967296",
    "lg %r2,524288(%r4)", "lg %r2,-524289(%r4)", "lg %r2,0(%r4,%r5,%r6)",
    "sllg %r2,%r3,0(%r4,%r5)", "lg %r2,0(%r4", "nopr %r17", "bcr 16,%r14",
    "j 65536", "j -65538", "j 3", "jg 4294967296", "jg -4294967298",
    "jg -1", "j local", "larl %r2,foo@GOTENT", "br 14",
)

BODY = """\
body: aghi %r15,-160
    stg %r14,8(%r15)
    stg %r2,16(%r15)
    lgr %r5,%r3
    lghi %r2,0
.Lloop: lg %r4,16(%r15)
    agr %r2,%r4
    brctg %r5,.Lloop
    cghi %r2,35
    jne .Lbad
    larl %r1,.Ladd7
    basr %r14,%r1
    jg .Ldone
.Lbad: lghi %r2,97
.Ldone: lg %r14,8(%r15)
    aghi %r15,160
    br %r14
.Ladd7: aghi %r2,7
    br %r14
"""
# Keep the z14 fixture separate so the ordinary body still runs on z10.
MGRK_BODY = """\
    llilf %r3,0
    iihf %r3,0x80000000
    lghi %r0,3
    mgrk %r4,%r3,%r0
    cghi %r4,-2
    jne .Lbad_mul
    cgr %r5,%r3
    jne .Lbad_mul
    lghi %r5,-7
    lghi %r3,-6
    mgrk %r4,%r5,%r3
    cghi %r4,0
    jne .Lbad_mul
    lgr %r2,%r5
    br %r14
.Lbad_mul:
    lghi %r2,99
    br %r14
"""
WRAPPER = """\
.text
.globl _start
_start:
    lghi %r2,7
    lghi %r3,5
    brasl %r14,from_assemblair
    cghi %r2,42
    jne .Lbad
    lghi %r2,0
    j .Lfinish
.Lbad:
    lghi %r2,1
.Lfinish:
    lghi %r1,1
    svc 0
from_assemblair:
    .incbin "body.bin"
"""


def require(ok, msg):
    if not ok:
        raise RuntimeError(msg)


def run(*args, expected=0, **kwargs):
    p = sp.run(args, stdout=sp.PIPE, stderr=sp.PIPE, timeout=30, **kwargs)
    require((p.returncode == 0) == (expected == 0), (args, p.returncode, p.stdout, p.stderr))
    return p


def corpus():
    rows = [i for i in GOLDEN if not i.startswith(("j ", "jg ", "larl ", "brasl ", "brctg "))]
    r = random.Random(351)
    for mn in "lr ar sr cr basr lgr agr sgr msgr cgr clgr ltgr lgfr llgfr ngr ogr xgr".split():
        rows.extend(f"{mn} %r{a},%r{b}" for a, b in ((0, 0), (15, 15), (r.randrange(16), r.randrange(16))))
    for mn in "lghi aghi mghi cghi".split():
        rows.extend(f"{mn} %r{r.randrange(16)},{n}" for n in (-32768, -1, 0, 32767))
    for mn in "lgfi agfi cgfi clgfi llilf iihf iilf".split():
        ns = (-2147483648, -1, 0, 2147483647) if mn in ("lgfi", "agfi", "cgfi") else (0, 1, 2147483648, 4294967295)
        rows.extend(f"{mn} %r{r.randrange(16)},{n}" for n in ns)
    for mn in "lay lg stg lgb llgc lgh llgh lgf llgf stcy sthy sty".split():
        rows.extend(f"{mn} %r{r.randrange(16)},{n}{addr}" for n in (-524288, -4097, -1, 0, 1, 4095, 4096, 524287)
                    for addr in ("", "(%r4)", "(%r2,%r3)"))
    for mn in "lmg stmg sllg srlg srag".split():
        rows.extend(f"{mn} %r2,%r8,{n}{addr}" for n in (0, 1, 63, 512, 4096) for addr in ("", "(%r13)"))
    rows += [".Lbefore: nopr %r0"]
    for prefix in ("j", "jg"):
        rows.extend(f"{prefix}{suf} {label}" for suf in ("", "e", "ne", "l", "h", "le", "he", "o", "no")
                    for label in (".Lbefore", ".Lafter"))
    rows.extend(f"{mn} {arg},{label}" for mn, arg in (("brc", 8), ("brcl", 15), ("bras", "%r14"),
                ("brct", "%r4"), ("brctg", "%r5"), ("brasl", "%r6"), ("larl", "%r10"))
                for label in (".Lbefore-2", ".Lafter+2"))
    # Exercise every encoded mask and both address widths independently of
    # their short/long aliases elsewhere in the corpus.
    rows.extend(f"bcr {cc},%r{reg}" for cc in range(16) for reg in (0, 1, 14, 15))
    rows.extend(f"brc {cc},.Lbefore-2" for cc in range(16))
    rows.extend(f"brcl {cc},.Lafter+2" for cc in range(16))
    # GAS pads .text to four bytes; explicitly end this source on the same
    # boundary so the cross-check can compare every byte, not trim a tail.
    rows += [".Lafter: nopr %r0", "nopr %r0"]
    return rows


def main():
    asm = Path(sys.argv[1]).resolve(strict=True)
    generated = len(sys.argv) < 3 or sys.argv[2] == "generated"
    extra_goldens = RX_GOLDEN | SCALAR_GOLDEN | FPR_GOLDEN | PAIR_GOLDEN | MGRK_GOLDEN
    goldens = GOLDEN | CONTROL_GOLDEN | (extra_goldens if generated else {})
    negatives = (NEGATIVE + CONTROL_NEGATIVE + RX_NEGATIVE + SCALAR_NEGATIVE + FPR_NEGATIVE
                 + PAIR_NEGATIVE + MGRK_NEGATIVE
                 + (() if generated else tuple(extra_goldens)))
    for text, expected in goldens.items():
        require(run(asm, "s390x", text).stdout.strip() == expected.encode(), text)
    for text in negatives:
        rejected = run(asm, "s390x", text, expected=1)
        require(not rejected.stdout, text)
        if generated and text in ODD_PAIR + MGRK_ODD:
            require(b"first operand must name an even GPR pair" in rejected.stderr,
                    (text, rejected.stderr))
    body_source = BODY
    if generated:
        # Execute short-memory ST/L alongside the RXY frame operations.
        # L writes only the low 32 bits of r4, so initialize the full register.
        body_source = BODY.replace("stg %r2,16(%r15)", "st %r2,16(%r15)").replace(
            ".Lloop: lg %r4,16(%r15)", "    lghi %r4,0\n.Lloop: l %r4,16(%r15)")
        # LHI/AHI operate on the low word. Marry their negative result
        # to LCGR via the existing sign extension, then keep the +7 result.
        body_source = body_source.replace(
            ".Ladd7: aghi %r2,7",
            ".Ladd7: lhi %r4,-5\n    ahi %r4,-2\n    lgfr %r4,%r4\n"
            "    lcgr %r4,%r4\n    agr %r2,%r4")
        # DLGR consumes both halves; DSGR ignores the poisoned high half.
        # Check both result registers with nonzero divisors and small quotients.
        div_anchor = ".Ladd7: lhi %r4,-5"
        require(body_source.count(div_anchor) == 1, "missing unique pair execution anchor")
        body_source = body_source.replace(div_anchor, """\
.Ladd7: lghi %r4,1
    lghi %r5,5
    llilf %r3,0
    iihf %r3,0x80000000
    dlgr %r4,%r3
    cghi %r4,5
    jne .Lfp_bad
    cghi %r5,2
    jne .Lfp_bad
    lghi %r3,3
    lghi %r4,1234
    lghi %r5,-127
    dsgr %r4,%r3
    cghi %r4,-1
    jne .Lfp_bad
    cghi %r5,-42
    jne .Lfp_bad
    lhi %r4,-5""")
        # Exact binary64 19 and 23 from the frame, checking all ten
        # FPR rows and both displacement formats in the local callee.
        # All FPRs used are volatile in the native ABI.
        scalar_tail = "    agr %r2,%r4\n    br %r14\n"
        require(body_source.count(scalar_tail) == 1, "missing unique FPR execution anchor")
        body_source = body_source.replace(scalar_tail, """\
    agr %r2,%r4
    llilf %r4,0
    iihf %r4,0x40330000
    stg %r4,24(%r15)
    iihf %r4,0x40370000
    stg %r4,32(%r15)
    ld %f0,24(%r15)
    ldy %f2,32(%r15)
    ldr %f4,%f0
    adbr %f4,%f2
    sdbr %f4,%f0
    mdbr %f4,%f0
    ddbr %f4,%f0
    cdbr %f4,%f2
    jne .Lfp_bad
    adbr %f4,%f0
    std %f4,40(%r15)
    ldy %f6,40(%r15)
    stdy %f6,48(%r15)
    lg %r4,48(%r15)
    llilf %r5,0
    iihf %r5,0x40450000
    cgr %r4,%r5
    je .Lfp_ok
.Lfp_bad:
    lghi %r2,98
.Lfp_ok:
    br %r14
    nopr %r0
""")

    gas = os.environ.get("ASSEMBLAIR_S390X_AS") or shutil.which("s390x-linux-gnu-as")
    cross_ld = os.environ.get("ASSEMBLAIR_S390X_LD") or shutil.which("s390x-linux-gnu-ld")
    llvm = shutil.which("llvm-mc")
    objcopy = shutil.which("llvm-objcopy")
    qemu = shutil.which("qemu-s390x")
    references = []
    if gas:
        references.append(("GNU", [gas, "-march=z10"]))
    if llvm and b"SystemZ" in run(llvm, "--version").stdout:
        references.append(("LLVM", [llvm, "--triple=s390x-linux-gnu", "--mcpu=z10", "--filetype=obj"]))

    with tempfile.TemporaryDirectory(prefix="assemblair-s390x-") as temp:
        d = Path(temp)
        raw = d / "bad.bin"
        bad = ("j unknown\n", ".Lhere: j .Lhere+1\n", ".Lhere: j .Lhere+65536\n",
               ".Lhere: jg .Lhere-4294967298\n", ".Lhere: jg .Lhere+9223372036854775808\n",
               ".Lhere: j .Lhere+\n", ".Ldup: nopr %r0\n.Ldup: br %r14\n", ".text\n",
               "2: j 2b\n", "brasl %r14,extern@PLT\n", "lgr %r1,%r2\x00\n",
               "lgr %r2,%r4\n.Lodd: dsgr %r1,%r2\n", "lgr %r2,%r4\nmgrk %r1,%r2,%r0\n")
        for text in bad:
            raw.write_bytes(b"not replaced")
            p = run(asm, "s390x", "-", "-o", raw, expected=1, input=text.encode())
            require(b"<stdin>:" in p.stderr and raw.read_bytes() == b"not replaced", (text, p.stderr))
        body = d / "body.bin"
        run(asm, "s390x", "-", "-o", body, input=body_source.encode())
        rows = corpus()
        if generated:
            rows += list(RX_GOLDEN)
            for mnemonic in ("la", "l", "st"):
                rows.extend(f"{mnemonic} %r15,{d}{a}" for d in (0, 1, 4094, 4095)
                            for a in ("", "(%r15)", "(%r13,%r8)"))
            rows += list(SCALAR_GOLDEN)
            for mnemonic in ("lhi", "ahi"):
                rows.extend(f"{mnemonic} %r{reg},{n}" for reg in (0, 1, 7, 15)
                            for n in (-32768, -1, 0, 1, 32767))
            rows.extend(f"lcgr %r{a},%r{b}" for a in range(16) for b in range(16))
            rows += list(PAIR_GOLDEN)
            for mnemonic in ("dsgr", "dlgr"):
                rows.extend(f"{mnemonic} %r{a},%r{b}" for a in range(0, 16, 2) for b in range(16))
            rows += list(FPR_GOLDEN)
            for mnemonic in ("ldr", "adbr", "cdbr", "mdbr", "ddbr", "sdbr"):
                rows.extend(f"{mnemonic} %f{a},%f{b}" for a in range(16) for b in range(16))
            for mnemonic in ("ld", "std", "ldy", "stdy"):
                disps = (0, 1, 4094, 4095) if mnemonic in ("ld", "std") else (
                    -524288, -4097, -1, 0, 1, 4095, 4096, 524287)
                rows.extend(f"{mnemonic} %f15,{d}{a}" for d in disps
                            for a in ("", "(%r15)", "(%r13,%r8)"))
        require(len(rows) > 400, len(rows))
        source = d / "corpus.s"
        source.write_text("\n".join(rows) + "\n" + body_source)
        image = d / "image.bin"
        run(asm, "s390x", source, "-o", image)
        require(image.read_bytes().endswith(body.read_bytes()), "body mismatch with source placement")
        for name, tool in references:
            if not objcopy:
                print(f"SKIP {name} differential: llvm-objcopy unavailable")
                continue
            run(*tool, "-o", d / "ref.o", source)
            run(objcopy, "-O", "binary", "--only-section=.text", d / "ref.o", d / "ref.bin")
            require(image.read_bytes() == (d / "ref.bin").read_bytes(), f"{name} .text differs")
            print(f"{name} matched {len(rows)} corpus lines and runtime body ({image.stat().st_size} bytes)")
        link = cross_ld or shutil.which("ld.lld")
        if qemu and link and references:
            # External asm/link only package an ELF test executable; the
            # called function's exact bytes always came from Assemblair.
            (d / "wrap.s").write_text(WRAPPER)
            run(*references[0][1], "-o", "wrap.o", "wrap.s", cwd=d)
            run(link, "-m", "elf64_s390", "-o", "run", "wrap.o", cwd=d)
            run(qemu, "./run", cwd=d)
            print("qemu-s390x executed Assemblair sum loop, stack loads/stores and local call: 42")
        else:
            print("SKIP QEMU execution: assembler, s390x linker, or qemu-s390x unavailable")
        if generated:
            # Exercise each legal field combination, including input aliasing
            # with either output register and odd R2/R3 (which are not pairs).
            mul_corpus = "".join(f"mgrk %r{a},%r{b},%r{c}\n" for a in range(0, 16, 2)
                                 for b in range(16) for c in range(16))
            source.write_text(MGRK_BODY + mul_corpus)
            run(asm, "s390x", source, "-o", image)
            run(asm, "s390x", "-", "-o", body, input=MGRK_BODY.encode())
            require(image.read_bytes().startswith(body.read_bytes()), "MGRK body placement")
            for name, tool in references:
                if not objcopy:
                    continue
                z14 = [arg.replace("=z10", "=z14") for arg in tool]
                run(*z14, "-o", d / "ref.o", source)
                run(objcopy, "-O", "binary", "--only-section=.text", d / "ref.o", d / "ref.bin")
                require(image.read_bytes() == (d / "ref.bin").read_bytes(), f"{name} MGRK .text differs")
                # The same instruction is not an implicit z10 capability.
                run(*tool, "-o", d / "unsupported.o", source, expected=1)
                print(f"{name} z14 matched 2048 MGRK field combinations and runtime body")
            if qemu and link and references:
                run(*references[0][1], "-o", "wrap.o", "wrap.s", cwd=d)
                run(link, "-m", "elf64_s390", "-o", "run", "wrap.o", cwd=d)
                run(qemu, "-cpu", "max", "./run", cwd=d)
                print("qemu-s390x executed Assemblair MGRK signed high/low products and alias: 42")
            else:
                print("SKIP MGRK QEMU execution: assembler, s390x linker, or qemu-s390x unavailable")
    print(f"{len(goldens)} goldens, {len(negatives)} rejected instructions, {len(bad)} rejected source files")


if __name__ == "__main__":
    main()
