"""MCST byte oracle, raw source fixups and optional real E2K execution."""
import os
from pathlib import Path
import shutil
import struct
import subprocess as sp
import sys
import tempfile

tool = Path(sys.argv[1]).resolve()

def words(*v):
    return struct.pack(f"<{len(v)}I", *v)

def stmt(text, ok=True):
    p = sp.run([tool, "e2k", text], capture_output=True, timeout=10)
    if not ok:
        assert p.returncode and not p.stdout and b"E2K" in p.stderr, (text, p)
        return b""
    assert p.returncode == 0, (text, p)
    return bytes.fromhex(p.stdout.decode())

# The independent byte vectors were emitted by MCST gas 2.41-29.023,
# OpenE2K/binutils-gdb b4bebd94; some also appear in compiler/tests/test_e2k_encode.c.
matrix = {
    "nop 0": words(0, 0),
    "nop 5": words(0x280, 0),
    "setwd wsz=16,nfx=1,dbl=0": words(0x8011, 0, 0, 0x210),
    "setbn rbs=8,rsz=7,rcur=0": words(0x8001, 0x440001c8),
    "setbn rbs=2,rsz=3,rcur=1": words(0x8001, 0x440010c2),
    "{setwd wsz=16,nfx=1,dbl=0; setbn rbs=8,rsz=7,rcur=0}":
        words(0x8011, 0x040001c8, 0, 0x210),
    "{setbn rbs=2,rsz=3,rcur=1; addd,0 1,2,%dr5}":
        words(0x04008012, 0x11c1c285, 0x440010c2, 0),
    "addd,0 %dr1,%dr2,%dr3": words(0x04000001, 0x11818283),
    "{addd,0 1,2,%dg15; addd,1 %db[127],%dg8,%dr63}":
        words(0x0C000012, 0x11C1C2EF, 0x117FE8BF, 0),
    "ldd,0 0,0,%dr2": words(0x04000001, 0x67c0c082),
    "ldd,0 31,%dr1,%dr2": words(0x04000001, 0x67df8182),
    "ldd,0 8,0x800020,%dr2": words(0x04000011, 0x67c8d882, 0, 0x00800020),
    "std,2 8,%dr1,%dr2": words(0x10000001, 0x27c88182),
    "std,2 8,-16,%dr2": words(0x10000011, 0x27c8d482, 0, 0xfff00000),
    "{ldd,0 %dr1,-8,%dr2; std,2 %dr2,-16,%dr4}":
        words(0x14000012, 0x6781D482, 0x2782D084, 0xFFF8FFF0),
    "{ldd,0 %dr1,0x10000,%dr2; std,2 %dr2,-0x10000,%dr4}":
        words(0x14000022, 0x6781D882, 0x2782D984, 0, 0xFFFF0000, 0x00010000),
    "{addd,0 1,-32,%dr3; addd,1 %dr4,-32,%dr5; "
    "addd,2 %dr2,-32,%dr7; addd,3 %dr8,-32,%dr9}":
        words(0x3C000024, 0x11C1D483, 0x1184D485, 0x1182D487, 0x1188D489, 0xFFE00000),
    "{subd,0 1,%dr0,%dr2 ? %pred1; addd,1 %dr0,1,%dr3 ? ~%pred7; "
    "addd,2 %dr7,2,%dr13 ? ~%pred9; subd,3 5,%dr6,%dr9 ? %pred1}":
        words(0x3C020034, 0x13C18082, 0x1180C183, 0x1187C28D,
              0x13C58689, 0, 0x12694461, 0x04610967),
    "scls,0 %r1,%r2,%r3": words(0x04000001, 0x14818283),
    "scld,4 %dr1,%r2,%dr3": words(0x40000001, 0x15818283),
    "scrs,2 %r1,31,%r3": words(0x10000011, 0x1681d483, 0, 0x001f0000),
    "scrd,5 %dr1,63,%dr3": words(0x80000011, 0x1781d483, 0, 0x003f0000),
    "popcnts,1 %r1,%r2": words(0x08000001, 0x66c08182),
    "popcntd,4 %dr1,%dr2": words(0x40000001, 0x67c08182),
    "lzcnts,4 %r63,%r0": words(0x40000001, 0x64c0bf80),
    "lzcntd,1 %dr12,%dr7": words(0x08000001, 0x65c08c87),
    "bitrevs,3 %r3,%r4": words(0x20000001, 0x26c08384),
    "bitrevd,0 %dr2,%dr3": words(0x04000001, 0x27c08283),
    "bitrevd,3 22,%dr5": words(0x20000011, 0x27c0d485, 0, 0x00160000),
    "{popcnts,1 %r0,%r1 ? ~%pred7; bitrevd,3 %dr2,%dr3}":
        words(0x28010012, 0x66c08081, 0x27c08283, 0x09670000),
    "{scld,0 %dr1,%r2,%dr3; scrd,5 %dr4,1,%dr5}":
        words(0x84000012, 0x15818283, 0x1784c185, 0),
    "cmpedb,0 %dr0,%dr1,%pred3": words(0x04000001, 0x21808143),
    "cmpbsb,0 %dr1,20,%pred7": words(0x04000011, 0x2081d427, 0, 0x00140000),
    "cmpbdb,1 %dr1,20,%pred7": words(0x08000011, 0x2181d427, 0, 0x00140000),
    "cmpbesb,3 %dr1,20,%pred7": words(0x20000011, 0x2081d467, 0, 0x00140000),
    "cmpbedb,4 %dr1,20,%pred7": words(0x40000011, 0x2181d467, 0, 0x00140000),
    "cmplsb,0 %dr1,20,%pred7": words(0x04000011, 0x2081d4c7, 0, 0x00140000),
    "cmpldb,1 %dr1,20,%pred7": words(0x08000011, 0x2181d4c7, 0, 0x00140000),
    "cmplesb,3 %dr1,20,%pred7": words(0x20000011, 0x2081d4e7, 0, 0x00140000),
    "cmpledb,4 %dr1,20,%pred7": words(0x40000011, 0x2181d4e7, 0, 0x00140000),
    "cmpandesb,0 %dr1,20,%pred7": words(0x04000011, 0x2281d447, 0, 0x00140000),
    "cmpandedb,1 %dr1,20,%pred7": words(0x08000011, 0x2381d447, 0, 0x00140000),
    "disp %ctpr1,.-176": words(0x4001, 0x4FFFFFEA),
    "ibranch .-184": words(0x5012, 0xC0000020, 0x0FFFFFE9, 0),
    "ibranch .+32 ? ~%pred7": words(0x5012, 0xC0000067, 4, 0),
    "ct %ctpr3": words(0x1001, 0xC0000C20),
    "ct %ctpr2 ? %pred4": words(0x1001, 0xC0000844),
    "return %ctpr3": words(0x4001, 0xF0000000),
}

for text, expected in matrix.items():
    actual = stmt(text)
    assert actual == expected, (text, actual.hex(), expected.hex())
assert stmt("addd %dr1,%dr2,%dr3") == matrix["addd,0 %dr1,%dr2,%dr3"]

# Implicit placement still uses AIR's operation-specific channel masks.
assert stmt("lzcntd %dr12,%dr7") == matrix["lzcntd,1 %dr12,%dr7"]
assert stmt("bitrevd %dr2,%dr3") == matrix["bitrevd,0 %dr2,%dr3"]
for text in (
    "", "nop 8", "nop; nop", "{nop; nop 0}", "{nop;}", "nop\nnop", "{nop", "nop}",
    "addd %dr64,1,%dr2", "addd %d,1,%dr2", "addd %dg32,1,%dr2",
    "addd %db[128],1,%dr2", "addd,6 %dr1,1,%dr2", "addd 32,1,%dr2",
    "addd %dr1,9223372036854775808,%dr2", "addd %dr1,1,%dr2 ? %pred32",
    "cmpbdb,2 %dr1,20,%pred7", "cmpandedb,5 %dr1,20,%pred7",
    "cmpldb %dr1,20,%dr7", "cmpbedb %dr1,20,%pred32",
    "cmpbesb %dr1,0x100000000,%pred7", "cmpledb 32,20,%pred7",
    "{addd,0 %dr1,1,%dr2; addd,0 %dr2,1,%dr3}",
    "{std,2 %dr1,0,%dr2; ldd,3 %dr3,0,%dr4}",
    "scld,6 %dr1,0,%dr2", "scrs %r1,0x100000000,%r2",
    "popcnts,0 %r1,%r2", "lzcntd,5 %dr1,%dr2", "bitrevs,2 %r1,%r2",
    "lzcntd %dr1", "bitrevd %dr1,%dr2,%dr3", "popcnts %r1,%r64",
    "popcnts 0x100000000,%r0", "lzcntd 0,1", "bitrevs %r0,%r1 ? %pred32",
    "{popcntd,1 %dr0,%dr1; bitrevd,1 %dr2,%dr3}",
    "{lzcnts %r0,%r1; lzcntd %dr0,%dr2; popcnts %r0,%r3}",
    "ldd 32,%dr1,%dr2", "ldd -1,%dr1,%dr2", "std 32,%dr1,%dr2",
    "std,0 %dr1,0,%dr2", "std,0 8,%dr1,%dr2", "setwd wsz=0,nfx=1,dbl=0",
    "disp %ctpr0,0", "ct %ctpr4", "return %ctpr2", "ibranch target",
    "setbn rbs=64,rsz=7,rcur=0", "setbn rbs=8,rsz=64,rcur=0",
    "setbn rbs=8,rsz=7,rcur=8", "setbn rbs=63,rsz=63,rcur=0",
    "{setwd wsz=4,nfx=1,dbl=0; setbn rbs=2,rsz=3,rcur=0}",
    "{setbn rbs=2,rsz=3,rcur=0; setwd wsz=4,nfx=1,dbl=0}",
    "{setbn rbs=0,rsz=0,rcur=0; setbn rbs=0,rsz=0,rcur=0}",
    "{setbn rbs=2,rsz=3,rcur=0; addd 1,2,%db[0]}",
    "{addd %db[0],2,%dr0; setbn rbs=2,rsz=3,rcur=0}",
    "setwd nfx=1,wsz=16,dbl=0", "setwd wsz=0,nfx=1,dbl=0",
    "setbn rbs=1,rsz=2,rcur=3", "setbn rbs=1,rsz=2,rcur=0,nfx=0",
    "{setwd wsz=16,nfx=1,dbl=0; setbn rbs=14,rsz=2,rcur=0}",
    "{setbn rbs=14,rsz=2,rcur=0; setwd wsz=16,nfx=1,dbl=0}",
    "{disp %ctpr2,0; ct %ctpr2}", "{return %ctpr3; ct %ctpr3}",
    "return %ctpr2", "return %ctpr3 ? %pred1", "ct %ctpr0",
    "disp %ctpr1,6", "ibranch -4", "ibranch -1073741832",
    "ibranch 1073741824", "disp %ctpr2,1073741824", "call %ctpr1,wbs=4",
):
    stmt(text, False)
assert stmt("ibranch -1073741824") == words(0x5012, 0xC0000020, 0x08000000, 0)
assert stmt("ibranch 1073741816") == words(0x5012, 0xC0000020, 0x07FFFFFF, 0)

with tempfile.TemporaryDirectory(prefix="assemblair-e2k-") as tmp:
    wd = Path(tmp)
    out = wd / "test.bin"
    gas = os.environ.get("ASSEMBLAIR_E2K_AS") or shutil.which("e2k-linux-gnu-as")
    objcopy = os.environ.get("ASSEMBLAIR_E2K_OBJCOPY") or shutil.which("e2k-linux-gnu-objcopy")

    def source(text, ok=True, diagnostic=b""):
        p = sp.run([tool, "e2k", "-", "-o", out], input=text.encode(),
                   capture_output=True, timeout=10)
        if ok:
            assert p.returncode == 0, (text, p)
        else:
            assert p.returncode and diagnostic in p.stderr and not p.stdout, (text, p)
        return out.read_bytes()

    pc_text = ("head: nop 0 // 8-byte packet\r\n"
               "{ldd,0 %dr1,-8,%dr2; std,2 %dr2,-16,%dr4}\r\n"
               "disp %ctpr1,tail\r\n"
               "ibranch head ? ~%pred7\r\n"
               "tail: ct %ctpr1\r\n")
    pc_reference = b"".join((stmt("nop 0"), stmt("{ldd,0 %dr1,-8,%dr2; std,2 %dr2,-16,%dr4}"),
                             stmt("disp %ctpr1,24"), stmt("ibranch -32 ? ~%pred7"),
                             stmt("ct %ctpr1")))
    assert source(pc_text) == pc_reference

    # Reject unsupported object mode before reading stdin or opening output.
    for target in ("e2k", "s390x"):
        missing = wd / (target + ".o")
        for destination in (out, missing):
            p = sp.run([tool, target, "--elf", "-o", destination, "-"],
                       input=b"nop\n", capture_output=True, timeout=10)
            assert p.returncode == 2 and not p.stdout and (
                f"--elf is not supported for {target}".encode() in p.stderr), (target, p)
        assert not missing.exists() and out.read_bytes() == pc_reference
    assert source("nop\nibranch missing\n", False, b"<stdin>:2: undefined local label") == pc_reference
    assert source("again: nop\nagain: nop\n", False, b"<stdin>:2: duplicate label") == pc_reference
    assert source("ibranch target+8\ntarget: nop\n", False, b"<stdin>:1: ") == pc_reference
    assert source(".text\n", False, b"<stdin>:1: directives") == pc_reference
    # CS0 comes after the header, SS (if present) and ALS syllables.
    # This file's PC deltas are from the packet starts, not from CS0.
    packed_pc = (
        "head: {addd,0 %dr1,2,%dr3; disp %ctpr2,tail}\n"
        "nop 0\n"
        "{addd,0 %dr4,1,%dr5; ibranch head ? %pred7}\n"
        "tail: ct %ctpr2 ? ~%pred7\n"
    )
    packed_pc_bytes = source(packed_pc)
    assert packed_pc_bytes == b"".join((
        stmt("{addd,0 %dr1,2,%dr3; disp %ctpr2,40}"), stmt("nop 0"),
        stmt("{addd,0 %dr4,1,%dr5; ibranch -24 ? %pred7}"),
        stmt("ct %ctpr2 ? ~%pred7")))
    assert source("{disp %ctpr2,tail; ibranch tail}\ntail: nop 0\n",
                  False, b"<stdin>:1:") == packed_pc_bytes


    if gas and objcopy:
        def gas_bytes(text, quiet=False):
            src, obj, raw = (wd / name for name in ("oracle.s", "oracle.o", "oracle.bin"))
            src.write_text(".text\n.ignore ld_st_style\n.ignore strict_delay\n" + text)
            sp.run([gas, "-mcpu=elbrus-v3", "-mptr64", "-o", obj, src], check=True,
                   stderr=sp.PIPE if quiet else None, timeout=20)
            sp.run([objcopy, "-j", ".text", "-O", "binary", obj, raw], check=True, timeout=20)
            return raw.read_bytes()
        gas_text = "\n".join(s if s.startswith("{") else "{ " + s + " }" for s in matrix) + "\n"
        assert gas_bytes(gas_text) == b"".join(matrix.values()), "live MCST byte oracle differs"
        # Test all six channels for every admitted scalar mnemonic. Keep
        # this independent of the generated table and AIR's channel masks.
        scalar_cases = {}
        for width, r in (("s", "%r"), ("d", "%dr")):
            for op in "add sub and or xor shl shr sar mul scl scr".split():
                scalar_cases[op + width] = f"{r}1,{r}2,{r}3"
            for op in ("popcnt", "lzcnt", "bitrev"):
                scalar_cases[op + width] = f"{r}1,{r}3"
            for op in "cmpe cmpb cmpbe cmpl cmple cmpande".split():
                scalar_cases[op + width + "b"] = f"{r}1,{r}2,%pred7"
        for width in "bhwd":
            scalar_cases["ld" + width] = "%dr1,%dr2,%dr3"
            scalar_cases["st" + width] = "%dr1,%dr2," + ("%dr3" if width == "d" else "%r3")
        accepted = rejected = 0
        for opname, operands in scalar_cases.items():
            first = None
            for channel in range(6):
                text = f"{opname},{channel} {operands}"
                try:
                    expected = gas_bytes("{ " + text + " }\n", quiet=True)
                except sp.CalledProcessError as e:
                    if e.cmd[0] != gas:
                        raise
                    stmt(text, False)
                    rejected += 1
                else:
                    assert stmt(text) == expected, text
                    if first is None:
                        first = expected
                    accepted += 1
            assert first is not None and stmt(f"{opname} {operands}") == first, opname
        print(f"E2K: {accepted} valid and {rejected} invalid scalar-channel cases match MCST gas")
        gas_pc = ("head: { nop 0 }\n{ ldd,0 %dr1,-8,%dr2; std,2 %dr2,-16,%dr4 }\n"
                  "{ disp %ctpr1,tail }\n{ ibranch head ? ~%pred7 }\ntail: { ct %ctpr1 }\n")
        assert gas_bytes(gas_pc) == pc_reference, "live MCST local-label oracle differs"
        assert gas_bytes(packed_pc.replace("\nnop 0\n", "\n{nop 0}\n").replace(
            "tail: ct %ctpr2 ? ~%pred7", "tail: {ct %ctpr2 ? ~%pred7}")) == packed_pc_bytes
        print(f"E2K: {len(matrix)} packets plus both local-label directions match live MCST gas")
    else:
        print(f"E2K: {len(matrix)} pinned MCST golden packets; live assembler not available")

    qemu = os.environ.get("ASSEMBLAIR_E2K_QEMU") or shutil.which("qemu-e2k")
    if qemu:
        # Tiny test-only ELF container. No Assemblair ELF output is involved.
        # Startup/exit follow the existing run_qemu_e2k_elf.c Linux convention:
        # {setwd wsz=12,nfx=1,dbl=0; sdisp %ctpr1,3; nop 4} and
        # {call %ctpr1,wbs=4}, with syscall number/result in dr8/dr9.
        start = words(0xC212, 0x60000003, 0, 0x190)
        finish = words(0x9012, 0xC0000420, 0x50000004, 0)
        if gas and objcopy:
            assert gas_bytes("{ setwd wsz=12,nfx=1,dbl=0; sdisp %ctpr1,3; nop 4 }\n"
                             "{ call %ctpr1,wbs=4 }\n") == start + finish
        exe = wd / "run"
        def execute(body, status):
            assert len(body) % 8 == 0 and len(start + body + finish) < 4096
            ident = b"\x7fELF\x02\x01\x01" + bytes(9)
            eh = struct.pack("<16sHHIQQQIHHHHHH", ident, 2, 175, 1, 0x401000, 64, 0,
                             3 << 24, 64, 56, 2, 0, 0, 0)
            code = struct.pack("<II6Q", 1, 5, 0, 0x400000, 0x400000, 8192, 8192, 4096)
            data = struct.pack("<II6Q", 1, 6, 8192, 0x800000, 0x800000, 4096, 4096, 4096)
            image = (eh + code + data).ljust(4096, b"\0") + start + body + finish
            exe.write_bytes(image.ljust(12288, b"\0"))
            exe.chmod(0o755)
            p = sp.run([qemu, exe], capture_output=True, timeout=20)
            assert p.returncode == status, (status, p)

        for invert, status in (("", 42), ("~", 99)):
            body = source(f"""
addd,0 0,0x800030,%dr1
addd,0 0,38,%dr2
nop 4
std,2 %dr1,-8,%dr2
nop 5
ldd,0 %dr1,-8,%dr3
nop 5
addd,0 %dr3,4,%dr0
nop 3
cmpedb,0 %dr0,42,%pred1
nop 3
ibranch .Ldone ? {invert}%pred1
addd,0 0,99,%dr0
.Ldone: {{addd,0 0,1,%dr8; addd,1 0,%dr0,%dr9}}
nop 4
""")
            execute(body, status)
        print("E2K: emitted arithmetic/store/load/predicated-branch body exited 42 and 99 under QEMU")

        for invert, status in (("", 42), ("~", 99)):
            execute(source(f"""
addd 0,42,%dr0
nop 4
cmpedb %dr0,42,%pred7
disp %ctpr2,done
nop 4
ct %ctpr2 ? {invert}%pred7
addd 0,99,%dr0
done: {{addd,0 0,1,%dr8; addd,1 0,%dr0,%dr9}}
nop 4
"""), status)
        print("E2K: prepared DISP/CT taken and untaken paths exited 42 and 99 under QEMU")

        # CALL remains wrapper-only. The target's RETURN and CT are emitted
        # through public raw source: its dr0 maps to the caller's dr8.
        call2 = words(0x9012, 0xC0000820, 0x50000004, 0)
        # Native transfer can invalidate the saved syscall target in CTPR1.
        # Reprepare it in the external test wrapper after the return.
        prepare_exit = words(0x4001, 0x60000003)
        if gas and objcopy:
            assert gas_bytes("{call %ctpr2,wbs=4}\n{sdisp %ctpr1,3}\n") == call2 + prepare_exit
        callee = source("""
setwd wsz=8,nfx=1,dbl=0
addd 0,42,%dr0
return %ctpr3
nop 4
ct %ctpr3
""")
        exit_args = source("""
nop 4
addd 0,%dr8,%dr9
nop 4
addd 0,1,%dr8
nop 4
""")
        skip = stmt(f"ibranch {len(stmt('ibranch 0')) + len(callee)}")
        callee_offset = len(stmt("disp %ctpr2,0")) + len(stmt("nop 4")) + len(call2 + exit_args + skip)
        body = stmt(f"disp %ctpr2,{callee_offset}") + stmt("nop 4") + call2 + exit_args + skip + callee
        execute(body + prepare_exit + stmt("nop 4"), 42)
        print("E2K: raw SETWD/RETURN/CT returned 42 to the wrapper caller under QEMU")

        # Validate the window mapping, not just SETBN decode. %db[0] must
        # address the fixed register at pair rbs+rcur in the next bundle.
        for rcur in (0, 1):
            execute(source(f"""
setbn rbs=2,rsz=3,rcur={rcur}
nop 4
addd 0,39,%db[0]
nop 4
addd %dr{2*(2+rcur)},3,%dr0
nop 4
{{addd,0 0,1,%dr8; addd,1 0,%dr0,%dr9}}
nop 4
"""), 42)
        print("E2K: SETBN based register mapping (rcur=0 and 1) executed under QEMU")

        # Store using an immediate + register address and reload the same
        # address using two immediates (the second is a long literal).
        execute(source("""
addd 0,0x800020,%dr1
addd 0,38,%dr2
nop 4
std,2 8,%dr1,%dr2
nop 5
ldd,0 8,0x800020,%dr3
nop 5
addd %dr3,4,%dr0
nop 4
{addd,0 0,1,%dr8; addd,1 0,%dr0,%dr9}
nop 4
"""), 42)
        print("E2K: immediate-first load/store addressing exited 42 under QEMU")

        # Compare *whole* 32-/64-bit results in the guest, not just their
        # low exit-status byte. On mismatch the program returns the case ID.
        cases = []
        for width, suffix in ((32, "s"), (64, "d")):
            mask = (1 << width) - 1
            val = (1 << (width-1)) | 0x125
            def signed(v):
                return v if v < (1 << (width-1)) else v - (1 << width)
            for op, count, result in (
                ("scl", 4, ((val << 4) | (val >> (width-4))) & mask),
                ("scr", 9, ((val >> 9) | (val << (width-9))) & mask),
            ):
                cases.append((f"addd 0,{signed(val)},%dr1\naddd 0,{count},%dr2",
                              f"{op}{suffix} %dr1,%dr2,%dr3", suffix, signed(result)))
            for op, value, result in (
                ("popcnt", val, bin(val).count("1")), ("lzcnt", 0x125, width - 9),
                ("bitrev", val, int(f"{val:0{width}b}"[::-1], 2)),
            ):
                cases.append((f"addd 0,{signed(value)},%dr1",
                              f"{op}{suffix} %dr1,%dr3", suffix, signed(result)))
        checks = []
        for n, (setup, op, suffix, want) in enumerate(cases, 1):
            checks.append(f"{setup}\nnop 4\n{op}\nnop 4\n"
                          f"cmpe{suffix}b %dr3,{want},%pred1\nnop 4\n"
                          f"ibranch ok{n} ? %pred1\naddd 0,{n},%dr9\n"
                          f"ibranch done\nok{n}: nop 0")
        execute(source("\n".join(checks) +
                       "\naddd 0,77,%dr9\ndone: addd 0,1,%dr8\nnop 4\n"), 77)
        print(f"E2K: {len(cases)} full-width rotate/count/reverse results checked under QEMU")

        # Test both predicate polarities on register/immediate compares.
        # The same unsigned -1 is above 1 and signed -1 is below 1.
        checks = []
        for width in ("sb", "db"):
            for name, lhs, rhs, want in (
                ("cmpb", -1, 1, False), ("cmpb", 7, 20, True),
                ("cmpbe", 20, 20, True), ("cmpbe", 21, 20, False),
                ("cmpl", -1, 1, True), ("cmpl", 1, -1, False),
                ("cmple", -1, -1, True), ("cmple", 1, -1, False),
                ("cmpande", 2, 20, True), ("cmpande", 4, 20, False),
            ):
                n = len(checks) + 1
                inv = "" if want else "~"
                checks.append(f"addd 0,{lhs},%dr1\nnop 4\n"
                              f"{name}{width} %dr1,{rhs},%pred7\nnop 4\n"
                              f"ibranch pass{n} ? {inv}%pred7\naddd 0,{n},%dr9\n"
                              f"ibranch done\npass{n}: nop 0")
        execute(source("\n".join(checks) +
                       "\naddd 0,79,%dr9\ndone: addd 0,1,%dr8\nnop 4\n"), 79)
        print(f"E2K: {len(checks)} signed/unsigned/AND integer predicates checked under QEMU")
    else:
        print("E2K: runtime test skipped (qemu-e2k not installed)")
