"""Very small complete CIR v1 inputs exercise the separated link."""
import hashlib
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile

aircc = str(pathlib.Path(sys.argv[1]).resolve())


def cmd(*args, expected=None):
    p = subprocess.run(args, cwd=wd, text=True, capture_output=True, timeout=70)
    if expected is not None:
        assert p.returncode and expected in p.stderr, (args, p.returncode, p.stderr)
    else:
        assert not p.returncode, (args, p.returncode, p.stderr)
    return p.stdout


def run_and_verify(name, inlined):
    cmd(str(wd / name))
    body = cmd("objdump", "-d", "--disassemble=main", name)
    call = re.search(r"\bcall\w*\s+\S+\s+<step>", body)
    assert bool(call) != inlined, body
    assert re.search(r"(?m) T step$", cmd("nm", "-g", name))


def sections(data, name):
    """Test fixture builder for ordinary ELF64 section headers."""
    shoff = struct.unpack_from("<Q", data, 40)[0]
    entsize, count, string_id = struct.unpack_from("<HHH", data, 58)
    strings = struct.unpack_from("<Q", data, shoff+string_id*entsize+24)[0]
    for i in range(1, count):
        header = shoff+i*entsize
        name_pos = strings+struct.unpack_from("<I", data, header)[0]
        if data[name_pos:data.index(0, name_pos)] == name:
            yield header, struct.unpack_from("<QQ", data, header+24)


with tempfile.TemporaryDirectory(prefix="air-lto-objects-") as root:
    wd = pathlib.Path(root)
    (wd / "a.c").write_text("""
unsigned step(unsigned);
static volatile unsigned seed=5;
int main(void){ return (int)(step(seed)-66u); }
""")
    (wd / "b.c").write_text("unsigned step(unsigned x){return x*13+1;}\n")
    for mode in ("full", "thin"):
        for stem in ("a", "b"):
            path = stem+"-"+mode+".o"
            cmd(aircc, "-O2", "-flto="+mode, "-c", stem+".c", "-o", path)
            section = next(x for x in cmd("readelf", "-SW", path).splitlines()
                           if ".air.full.cir" in x)
            assert "PROGBITS" in section and re.search(r"\bE\s+0\s+0\s+", section), section
            data = bytearray((wd / path).read_bytes())
            [(_, (off, size))] = sections(data, b".air.full.stamp")
            assert size == 32
            got = data[off:off+size]
            data[off:off+size] = bytes(size)
            assert got == hashlib.sha256(data).digest(), path
    cmd(aircc, "-O2", "-c", "b.c", "-o", "native.o")
    (wd / "a.c").unlink()
    (wd / "b.c").unlink()
    for linker in [x for x in ("gcc", "clang") if shutil.which(x)]:
        cmd(linker, "a-full.o", "b-thin.o", "-o", linker+"-native")
        run_and_verify(linker+"-native", False)
        assert ".air.full." not in cmd("readelf", "-SW", linker+"-native")
    cmd(aircc, "-O2", "-fno-lto", "a-full.o", "b-thin.o", "-o", "air-native")
    run_and_verify("air-native", False)

    # objcopy may validly change the native symbol table without changing CIR.
    # Replay must reject the stale wrapper rather than resurrecting step.
    cmd("objcopy", "--localize-symbol=step", "b-thin.o", "localized.o")
    native_linkers = [x for x in ("gcc", "clang") if shutil.which(x)]
    for linker in [*native_linkers, aircc]:
        cmd(linker, "a-full.o", "localized.o", "-o", "native-unresolved",
            expected="undefined reference")
        assert not (wd / "native-unresolved").exists()

    cmd("objcopy", "--remove-section=.air.full.stamp", "b-thin.o", "missing-stamp.o")
    (wd / "bad").write_bytes(b"not an AIR artifact")
    cmd("objcopy", "--update-section", ".air.full.cir=bad", "b-thin.o", "bad.o")
    data = bytearray((wd / "b-thin.o").read_bytes())
    [(stamp_header, (off, _))] = sections(data, b".air.full.stamp")
    data[off] ^= 1
    (wd / "bad-stamp.o").write_bytes(data)
    [(_, (cir_offset, _))] = sections(data, b".air.full.cir")
    duplicate = bytearray(data)
    # Duplicate the stamp header in the unused .bss entry.
    [(empty_header, _)] = sections(data, b".bss")
    duplicate[empty_header:empty_header+64] = data[stamp_header:stamp_header+64]
    (wd / "duplicate-stamp.o").write_bytes(duplicate)
    overlapping = bytearray(data)
    struct.pack_into("<Q", overlapping, stamp_header+24, cir_offset)
    (wd / "overlap-stamp.o").write_bytes(overlapping)
    for artifact in ("missing-stamp.o", "bad-stamp.o", "bad.o", "overlap-stamp.o"):
        cmd(aircc, "-fno-lto", "a-full.o", artifact, "-o", "native-rewritten")
        run_and_verify("native-rewritten", False)
    for mode in ("full", "thin"):
        for layout in ("-pie", "-no-pie"):
            cmd(aircc, "-O2", "-flto="+mode, layout, "a-full.o", "b-thin.o", "-o", mode)
            run_and_verify(mode, True)
        cmd(aircc, "-O2", "-flto="+mode, "a-full.o", "native.o", "-o", "missing",
            expected="no AIR CIR section")
        assert not (wd / "missing").exists()
        for artifact, reason in (
            ("localized.o", "integrity mismatch"),
            ("bad.o", "integrity mismatch"),
            ("bad-stamp.o", "integrity mismatch"),
            ("missing-stamp.o", "missing AIR LTO integrity stamp"),
            ("duplicate-stamp.o", "duplicate AIR LTO integrity stamps"),
            ("overlap-stamp.o", "integrity stamp overlaps"),
        ):
            cmd(aircc, "-O2", "-flto="+mode, "a-full.o", artifact, "-o", "rejected",
                expected=reason)
            assert not (wd / "rejected").exists()
    (wd / "unsupported.c").write_text("double unsupported(double x){return x*2.0;}\n")
    cmd(aircc, "-O2", "-flto=full", "-c", "unsupported.c", "-o", "unsupported.o",
        expected="cannot write artifact")
    assert not (wd / "unsupported.o").exists()

# Compile one unit with mandatory stack observability, and don't repeat those
# flags at link. ELF native fallback and both AIR optimization modes preserve
# the requested frame and FDE for the exported function.
with tempfile.TemporaryDirectory(prefix="air-lto-codegen-") as root:
    wd = pathlib.Path(root)
    (wd / "instrumented.c").write_text("""
extern unsigned step(unsigned);
unsigned entry(unsigned v) {
    volatile unsigned saved=step(v);
    return saved;
}
""")
    (wd / "unmarked.c").write_text("""
unsigned entry(unsigned);
unsigned step(unsigned v){return v*13+1;}
int main(void){return (int)(entry(5)-66);}
""")
    cmd(aircc, "-O2", "-flto=thin", "-fasynchronous-unwind-tables",
        "-fno-omit-frame-pointer", "-c", "instrumented.c", "-o", "marked.o")
    cmd(aircc, "-O2", "-flto=full", "-c", "unmarked.c", "-o", "unmarked.o")
    if shutil.which("gcc"):
        cmd("gcc", "marked.o", "unmarked.o", "-o", "native")
    for mode in ("full", "thin"):
        cmd(aircc, "-O2", "-flto="+mode, "marked.o", "unmarked.o", "-o", mode)
    for exe in (("native",) if shutil.which("gcc") else ()) + ("full", "thin"):
        cmd(str(wd / exe))
        body = cmd("objdump", "-d", "--disassemble=entry", exe)
        assert re.search(r"\bpush\w*\s+%rbp", body), body
        assert re.search(r"\bmov\w*\s+%rsp,\s*%rbp", body), body
        symbols = cmd("nm", "-g", exe)
        match = re.search(r"(?m)^([a-f0-9]+) T entry$", symbols)
        assert match, symbols
        entry = int(match.group(1), 16)
        frames = cmd("readelf", "--debug-dump=frames", exe)
        assert any(int(x, 16)==entry for x in re.findall(r"pc=([a-f0-9]+)\.\.", frames)), frames
    # Incompatible non-additive choices cannot silently become the first
    # object's policy in a single merged AIR back end.
    cmd(aircc, "-O2", "-flto=full", "-falign-functions=32", "-c",
        "unmarked.c", "-o", "aligned.o")
    cmd(aircc, "-O2", "-flto=full", "marked.o", "aligned.o", "-o", "incompatible",
        expected="conflicting AIR Full LTO artifact backend options")
    assert not (wd / "incompatible").exists()
