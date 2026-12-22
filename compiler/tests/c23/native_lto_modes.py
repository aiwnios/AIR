"""Driver-level checks for the closed-world AIR LTO prototypes."""
import pathlib
import re
import subprocess
import sys
import tempfile

aircc = str(pathlib.Path(sys.argv[1]).resolve())


def command(args, cwd, diagnostic=None):
    p = subprocess.run(args, cwd=cwd, text=True, capture_output=True, timeout=60)
    if diagnostic is not None:
        assert p.returncode and diagnostic in p.stderr, (args, p.returncode, p.stderr)
    else:
        assert not p.returncode, (args, p.returncode, p.stderr)
    return p


def check(cwd):
    sources = {
        "entry.c": """
unsigned step(unsigned);
unsigned other(void);
static unsigned state=13;
static unsigned *p=&state;
int main(void) {
    unsigned x=other(), y=step(11);
    return x!=17 || y!=78 || *p!=13;
}
""",
        "step.c": """
static unsigned state=7;
unsigned step(unsigned x) { return x * 7 + 1; }
unsigned exported_step_state(void) { return state; }
""",
        "third.c": """
static unsigned state=17;
static unsigned *p=&state;
unsigned other(void) { return *p; }
""",
    }
    for name, text in sources.items():
        (cwd / name).write_text(text)
    args = [aircc, "-O2"]
    for mode in ("native", "thin", "full"):
        extra = [] if mode == "native" else ["-flto=" + mode]
        command([*args, *extra, *sources, "-o", mode], cwd)
        command([str(cwd / mode)], cwd)
        sym = command(["nm", "-g", mode], cwd).stdout
        assert re.search(r"(?m) T step$", sym), sym
        assert re.search(r"(?m) T exported_step_state$", sym), sym
        for layout in ("-pie", "-no-pie"):
            name = mode + layout
            command([*args, *extra, layout, *sources, "-o", name], cwd)
            command([str(cwd / name)], cwd)
    ordinary = command(["objdump", "-d", "--disassemble=main", "native"], cwd).stdout
    thin = command(["objdump", "-d", "--disassemble=main", "thin"], cwd).stdout
    assert re.search(r"\bcall\w*\s+\S+\s+<step>", ordinary), ordinary
    assert not re.search(r"\bcall\w*\s+\S+\s+<step>", thin), thin
    full = command(["objdump", "-d", "--disassemble=main", "full"], cwd).stdout
    assert not re.search(r"\bcall\w*\s+\S+\s+<step>", full), full
    plans = command([*args, "-flto=thin", "-###", *sources, "-o", "dry"], cwd).stderr
    assert plans.count("--air-thin-export") == len(sources), plans
    assert plans.count("--air-lto-peer=") == len(sources), plans
    assert not (cwd / "dry").exists()
    for mode in ("thin", "full"):
        command([*args, "-flto="+mode, "-fno-lto", *sources, "-o", "off"], cwd)
        assert (cwd / "off").read_bytes() == (cwd / "native").read_bytes()
    command([*args, "-flto=full", "entry.c", "-lm", "step.c", "third.c"],
            cwd, diagnostic="requires libraries after all source files")
    (cwd / "dup.c").write_text("unsigned step(unsigned x){return x+1;}\n")
    for mode in ("thin", "full"):
        command([*args, "-flto="+mode, *sources, "dup.c", "-o", "dup"], cwd,
                diagnostic="duplicate public definition" if mode == "full" else "step")
        assert not (cwd / "dup").exists()
    # Full mode moves actual functions and data, not source text concatenation.
    # The ordinary, thin, and merged executables each keep both address-taken
    # file-private objects with the same spelling and initialize their pointers.
    # Verify an ordinary object never becomes an eligible LTO unit implicitly.
    command([*args, "-c", "step.c", "-o", "plain.o"], cwd)
    for mode in ("thin", "full"):
        command([*args, "-flto="+mode, "entry.c", "plain.o", "third.c"],
                cwd, diagnostic="requires either all C sources or all AIR LTO objects")


with tempfile.TemporaryDirectory(prefix="air-lto-modes-") as path:
    check(pathlib.Path(path))
