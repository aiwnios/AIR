"""Very small complete CIR v1 inputs exercise the separated link."""
import pathlib
import re
import shutil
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
    cmd(aircc, "-O2", "-c", "b.c", "-o", "native.o")
    (wd / "a.c").unlink()
    (wd / "b.c").unlink()
    for linker in [x for x in ("gcc", "clang") if shutil.which(x)]:
        cmd(linker, "a-full.o", "b-thin.o", "-o", linker+"-native")
        run_and_verify(linker+"-native", False)
        assert ".air.full.cir" not in cmd("readelf", "-SW", linker+"-native")
    for mode in ("full", "thin"):
        cmd(aircc, "-O2", "-flto="+mode, "a-full.o", "b-thin.o", "-o", mode)
        run_and_verify(mode, True)
        cmd(aircc, "-O2", "-flto="+mode, "a-full.o", "native.o", "-o", "missing",
            expected="no AIR CIR section")
        assert not (wd / "missing").exists()
        (wd / "bad").write_bytes(b"not an AIR artifact")
        cmd("objcopy", "--update-section", ".air.full.cir=bad", "b-thin.o", "bad.o")
        cmd(aircc, "-O2", "-flto="+mode, "a-full.o", "bad.o", "-o", "rejected",
            expected="invalid AIR Full LTO artifact")
        assert not (wd / "rejected").exists()
    (wd / "unsupported.c").write_text("int many(int x){while(x>0) --x; return x;}\n")
    cmd(aircc, "-O2", "-flto=full", "-c", "unsupported.c", "-o", "unsupported.o",
        expected="cannot write artifact")
    assert not (wd / "unsupported.o").exists()
