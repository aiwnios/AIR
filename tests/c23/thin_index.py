"""Cross-module AIR ThinLTO plans, backend objects and executable semantics."""
import itertools
from pathlib import Path
import subprocess as sp
import sys
import tempfile

fe, index, cc = (str(Path(a).resolve()) for a in sys.argv[1:])
with tempfile.TemporaryDirectory(prefix="air-thin-index-") as directory:
    work = Path(directory)

    def call(args, *, error=None):
        p = sp.run(args, cwd=work, capture_output=True, timeout=30)
        if error is not None:
            assert p.returncode and error in p.stderr, (args, p.returncode, p.stderr)
        else:
            assert not p.returncode, (args, p.stderr)
        return p.stdout

    def write(name, source):
        (work / (name + ".c")).write_text(source)
        call([fe, "-O2", "--air-thin-export", "-o", name + ".sum", name + ".c"])

    def plan(names, error=None):
        return list(map(int, call([index, *itertools.chain.from_iterable(
            (n + ".sum", n + ".imports") for n in names)], error=error).split()))

    def read(name):
        return (work / (name + ".imports")).read_bytes()

    def emit(name):
        call([fe, "-O2", "--emit-air-asm", "--air-lto-own=" + name + ".sum",
              "--air-lto-peer=" + name + ".imports", "-o", name + ".s", name + ".c"])
        call([cc, "-c", name + ".s", "-o", name + ".o"])

    parts = ["app", "a", "b", "c"]
    app = """
unsigned fast(unsigned), slow(unsigned), second(unsigned);
extern __attribute__((visibility("hidden"))) unsigned h(unsigned);
unsigned (*volatile addr)(unsigned)=second;
int main(void) {
  if(addr!=second || addr(4)!=47 || slow(3)!=8 || h(7)!=5) return 1;
  for(unsigned i=0;i<8192;++i)
    if(fast(i) != (i*7u^13u)+17u || fast(~i) != ((~i)*7u^13u)+17u) return 2;
  return 0;
}"""
    a = """unsigned fast(unsigned x){return (x*7u^13u)+17u;}
unsigned unused(unsigned x){return x*5u;}"""
    b = """unsigned second(unsigned x){return x+43u;}
unsigned slow(unsigned x){static volatile unsigned bias=5;return x+bias;}
unsigned h(unsigned x){return x-2u;}"""
    write("app", app)
    write("a", a)
    write("b", b)
    write("c", "unsigned leaf(unsigned x){return x-1u;}")
    assert plan(parts) == [1, 0, 0, 0]
    originals = [read(i) for i in parts]
    assert b"fast" in originals[0] and not any(
        name in originals[0] for name in (b"unused", b"second", b"slow", b"leaf"))
    assert plan(parts[::-1]) == [0, 0, 0, 1]
    assert originals == [read(i) for i in parts]
    for name in parts:
        emit(name)
    relocs = call(["objdump", "-r", "app.o"]).decode()
    assert "fast" not in relocs and "second" in relocs and "slow" in relocs, relocs
    call([cc, *[n + ".o" for n in parts], "-o", "app"])
    call(["./app"])
    # The strong donor remains addressable, even with no call relocation.
    assert " fast" in call(["nm", "-g", "app"]).decode()

    # A change in the same donor but outside the import projection does not
    # affect the caller's backend input (the unit of incremental invalidation).
    write("a", a.replace("x*5u", "x*9u"))
    plan(parts)
    assert originals == [read(i) for i in parts]
    write("a", a.replace("17u", "18u"))
    plan(parts)
    assert originals[0] != read("app") and originals[1:] == [read(i) for i in parts[1:]]

    # Detect ambiguous definitions globally even when no caller references them.
    write("duplicate", "unsigned unused(unsigned x){return x;}")
    plan(parts + ["duplicate"], error=b"ambiguous participating definitions of 'unused'")
    # Both headers and variable-width record boundaries are checked.
    original = (work / "app.sum").read_bytes()
    for broken in (original[:-1], original + b"x", original[:5], original[:-1]+b"\x05fast"):
        (work / "app.sum").write_bytes(broken)
        plan(parts, error=b"invalid AIR ThinLTO summary")
    (work / "app.sum").write_bytes(original)

    # Typed frontend, not just the index, revalidates the replayed caller.
    (work / "app.c").write_text(app.replace("fast(~i)", "second(~i)"))
    call([fe, "-O2", "--emit-air-asm", "--air-lto-own=app.sum",
          "--air-lto-peer=app.imports","-o","changed.s","app.c"],
         error=b"summary changed between compilation passes")

    # Maximum 32 explicit input modules; repeated edges deduplicate before
    # lookup. Idle donors need no peer recipe. Reversing all units leaves
    # every projected plan byte-identical.
    modules = ["top", *["mod%02d" % i for i in range(31)]]
    for i, name in enumerate(modules[1:]):
        write(name, f"unsigned foo{i:02d}(unsigned v){{return v+{i};}}")
    write("top", "\n".join(f"unsigned foo{i:02d}(unsigned);" for i in range(31))
          + "\nunsigned top(unsigned v){return "
          + "+".join(f"foo{i:02d}(v)" for i in list(range(30, -1, -1))*2) + ";}")
    assert plan(modules) == [31]+[0]*31
    saved = [read(i) for i in modules]
    assert plan(modules[::-1]) == [0]*31+[31]
    assert saved == [read(i) for i in modules]
    p = saved[0]
    assert [p.index(f"foo{i:02d}".encode()) for i in range(31)] == sorted(
        p.index(f"foo{i:02d}".encode()) for i in range(31))
