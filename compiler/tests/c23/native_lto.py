#!/usr/bin/env python3
"""Check real cross-TU AIR inlining and fail-closed summary/link boundaries."""
import os
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path


cc = Path(sys.argv[1]).resolve()
gcc = sys.argv[2]
caller = r"""
#include <stdio.h>
unsigned transform(unsigned);
unsigned (*get_transform(void))(unsigned);
unsigned other(unsigned);
static volatile unsigned count = 4;
static __attribute__((noinline)) unsigned local(unsigned x) { ++count; return x + count; }
__attribute__((noinline)) unsigned cross(unsigned n) { return transform(n); }
int main(int argc, char **argv) {
  unsigned n = (unsigned)argc;
  if (get_transform() != transform) return 7;
  unsigned arg = n;
  unsigned value = cross(++arg);
  unsigned left = local(19), right = other(19);
  if (arg != n+1 || left != 24 || right != 102) return 8;
  if (value != 9u*((n+1)^85u)+17u || get_transform()(n) != 9u*(n^85u)+17u) return 9;
  printf("%u %u %u\n", value, left, right);
  return 0;
}
"""
callee = r"""
static volatile unsigned count = 82;
static __attribute__((noinline)) unsigned local(unsigned x) { ++count; return x + count; }
unsigned transform(unsigned n) { return 9u*(n^85u)+17u; }
unsigned (*get_transform(void))(unsigned) { return transform; }
unsigned other(unsigned n) { return local(n); }
"""

with tempfile.TemporaryDirectory(prefix="air-native-lto-") as tmp:
    work = Path(tmp)
    (work / "caller.c").write_text(caller)
    (work / "callee.c").write_text(callee)

    def compile(*args, error=None, frontend=None, fault=None):
        env = dict(os.environ)
        if frontend:
            env.update(AIRC23_FE=str(frontend), AIR_TEST_LTO_FAULT=fault)
        got = sp.run([cc, *args], cwd=work, env=env, capture_output=True, text=True, timeout=30)
        if error is None:
            assert got.returncode == 0, (args, got.stderr)
        else:
            assert got.returncode and error in got.stderr, (args, got.returncode, got.stderr)
        return got

    def disassemble(exe, symbol):
        return sp.check_output(["objdump", "-d", f"--disassemble={symbol}", work / exe], text=True)

    def invokes(exe, function, target):
        return re.search(r"\b(?:callq?|jmpq?)\b[^\n]*<" + target + r">", disassemble(exe, function))

    def run(exe, args=(), env=None):
        return sp.check_output([work / exe, *args], cwd=work, env=env, timeout=15)

    sources = ("caller.c", "callee.c")
    compile("-O2", *sources, "-o", "plain")
    compile("-O2", "-flto", *sources, "-o", "lto")
    compile("-O2", "-mabi=sysv", "-flto", *sources, "-o", "explicit-sysv")
    assert (work / "lto").read_bytes() == (work / "explicit-sysv").read_bytes()
    compile("-O2", "-flto", "-fno-lto", *sources, "-o", "cancelled")
    assert (work / "plain").read_bytes() == (work / "cancelled").read_bytes()
    assert invokes("plain", "cross", "transform")
    assert not invokes("lto", "cross", "transform")
    assert "<transform>:" in disassemble("lto", "transform"), "definition is still addressable"
    for args in ((), ("a",), ("a", "b", "c")):
        assert run("plain", args) == run("lto", args)

    # A participating executable's strong definition is not preempted by a
    # default-visible symbol in a preloaded DSO. Shared links are not admitted.
    (work / "preload.c").write_text("unsigned transform(unsigned x) { return x; }\n")
    sp.run([gcc, "-shared", "-fPIC", "preload.c", "-o", "preload.so"], cwd=work, check=True)
    preload = dict(os.environ, LD_PRELOAD=str(work / "preload.so"))
    assert run("plain") == run("plain", env=preload) == run("lto", env=preload)

    # Non-default visibility on just a caller declaration still constrains
    # the final ELF symbol, even when the real definition is default-visible.
    (work / "visibility-a.c").write_text(r"""
extern __attribute__((visibility("hidden"))) unsigned hidden_call(unsigned);
extern __attribute__((visibility("protected"))) unsigned protected_call(unsigned);
extern __attribute__((visibility("internal"))) unsigned internal_call(unsigned);
unsigned ordinary_call(unsigned);
unsigned etext(unsigned);
int main(void) {
  return hidden_call(1) + protected_call(2) + internal_call(3) + ordinary_call(4) + etext(5) != 50;
}
""")
    (work / "visibility-b.c").write_text(r"""
unsigned hidden_call(unsigned x) { return x+9; }
unsigned protected_call(unsigned x) { return x+8; }
unsigned internal_call(unsigned x) { return x+7; }
unsigned ordinary_call(unsigned x) { return x+6; }
unsigned etext(unsigned x) { return x+5; }
""")

    def symbol_binding(exe, name):
        table = sp.check_output(["readelf", "-Ws", work / exe], text=True)
        return sorted(tuple(line.split()[3:6]) for line in table.splitlines()
                      if line.split()[-1:] == [name] and line.split()[0].endswith(":"))

    for pie in ("-pie", "-no-pie"):
        vs = ("-O2", pie, "visibility-a.c", "visibility-b.c")
        compile(*vs, "-o", "visibility-plain")
        compile("-flto", *vs, "-o", "visibility-lto")
        for name in ("hidden_call", "protected_call", "internal_call", "etext"):
            assert invokes("visibility-plain", "main", name)
            assert invokes("visibility-lto", "main", name)
            baseline = symbol_binding("visibility-plain", name)
            assert baseline and baseline == symbol_binding("visibility-lto", name), (name, pie)
        assert invokes("visibility-plain", "main", "ordinary_call")
        assert not invokes("visibility-lto", "main", "ordinary_call")
        assert run("visibility-plain") == run("visibility-lto")

    # Mixed native machine objects remain valid with the normal linker, but
    # no external object or archive can participate in this LTO contract.
    for host in (gcc, shutil.which("clang")):
        if not host:
            continue
        sp.run([host, "-O2", "-c", "callee.c", "-o", "host.o"], cwd=work, check=True)
        compile("-O2", "caller.c", "host.o", "-o", "mixed")
        assert run("mixed") == run("plain")
        compile("-O2", "-flto", "caller.c", "host.o", error="does not support this input")
    compile("-O2", "-c", "callee.c", "-o", "air.o")
    compile("-O2", "-flto", "caller.c", "air.o", error="does not support this input")
    sp.run(["ar", "rcs", "archive.a", "air.o"], cwd=work, check=True)
    compile("-O2", "caller.c", "archive.a", "-o", "archived")
    assert run("archived") == run("plain")
    compile("-O2", "-flto", "caller.c", "archive.a", error="does not support this input")

    compile("-O2", "-flto", "-c", "callee.c", error="requires an -O2 or -O3")
    compile("-O2", "-flto", "-g", *sources, error="without -g")
    compile("-O2", "-flto", "-fno-inline", *sources, error="inlining enabled")
    compile("-O2", "-flto", "-shared", *sources, error="does not support this input")
    compile("-O2", "-flto", "-Wl,--wrap=transform", *sources, error="does not support this input")
    compile("-O2", "-flto", "-Xlinker", "--defsym=transform=other", *sources,
            error="does not support this input")
    compile("-O2", "-flto", "-mabi=ms", *sources, error="x86-64 SysV")
    compile("-O2", "-flto", "--air-linker=/usr/bin/gcc", *sources,
            error="requires the default system assembler/linker")
    compile("--emit-cir", "callee.c", "-o", "dump.cir")
    compile("-O2", "-flto", "caller.c", "dump.cir", error="unsupported input type")

    (work / "duplicate.c").write_text("unsigned transform(unsigned x) { return x; }\n")
    compile("-O2", "-flto", *sources, "duplicate.c", error="ambiguous participating definitions of 'transform'")
    (work / "weak.c").write_text("__attribute__((weak)) unsigned transform(unsigned x) { return x; }\n")
    compile("-O2", "-flto", "caller.c", "weak.c", error="does not support weak definitions")
    (work / "alias.c").write_text(
        'unsigned target(unsigned x) { return x; }\n'
        'extern __attribute__((alias("target"))) unsigned transform(unsigned);\n')
    compile("-O2", "-flto", "caller.c", "alias.c", error="weak declarations or aliases")
    (work / "asm.c").write_text('void barrier(void) { __asm__ volatile ("" ::: "memory"); }\n')
    compile("-O2", "-flto", *sources, "asm.c", error="does not support inline assembly")
    (work / "section.c").write_text(callee.replace("unsigned transform(unsigned n)",
        '__attribute__((section(".gnu.linkonce.t.air_lto"))) unsigned transform(unsigned n)'))
    compile("-O2", "caller.c", "section.c", "-o", "plain-section")
    assert run("plain-section") == run("plain")
    compile("-O2", "-flto", "caller.c", "section.c",
            error="does not support explicit function sections")
    (work / "data-section.c").write_text(
        'volatile unsigned x __attribute__((section(".gnu.linkonce.d.air_lto"))) = 5;\n')
    compile("-O2", "-flto", *sources, "data-section.c",
            error="does not support explicit data sections")

    # Same-sized but incompatible C signatures are not just ABI word shapes.
    (work / "signature-a.c").write_text("long mismatch(long); int main(void) { return mismatch(3); }\n")
    (work / "signature-b.c").write_text("long long mismatch(long long x) { return x; }\n")
    compile("-O2", "-flto", "signature-a.c", "signature-b.c",
            error="incompatible declaration for 'mismatch'")
    (work / "barrier.c").write_text(callee.replace("unsigned transform(unsigned n) {",
        "__attribute__((noinline)) unsigned transform(unsigned n) {"))
    compile("-O2", "-flto", "caller.c", "barrier.c", "-o", "barrier")
    assert invokes("barrier", "cross", "transform") and run("barrier") == run("plain")
    (work / "barrier-caller.c").write_text(caller.replace("unsigned transform(unsigned);",
        "__attribute__((noinline)) unsigned transform(unsigned);"))
    compile("-O2", "-flto", "barrier-caller.c", "callee.c", "-o", "barrier-caller")
    assert invokes("barrier-caller", "cross", "transform") and run("barrier-caller") == run("plain")

    # Tamper between the private summary and emit jobs using the existing
    # injectable frontend. The normal destination must remain untouched.
    wrapper = work / "intercept"
    wrapper.write_text(f"""#!{sys.executable}
import os, sys
from pathlib import Path
args = sys.argv[1:]
peer = next((p.split('=', 1)[1] for p in args if p.startswith('--air-lto-peer=')), None)
if peer:
    fault = os.environ.get('AIR_TEST_LTO_FAULT')
    path = Path(peer)
    if fault == 'missing': path.unlink()
    if fault == 'corrupt': path.write_bytes(path.read_bytes()[:-1])
    if fault == 'changed' and args[-1] == 'callee.c':
        source = Path(args[-1])
        source.write_text(source.read_text().replace('+17u', '+23u'))
os.execv({str(cc.with_name('airc23-fe'))!r}, [{str(cc.with_name('airc23-fe'))!r}, *args])
""")
    wrapper.chmod(0o755)
    for fault, info in (("missing", "cannot open AIR LTO summary"),
                        ("corrupt", "invalid AIR LTO summary"),
                        ("changed", "summary changed between compilation passes")):
        (work / "callee.c").write_text(callee)
        (work / "preserved").write_bytes(b"not published")
        compile("-O2", "-flto", *sources, "-o", "preserved", frontend=wrapper, fault=fault, error=info)
        assert (work / "preserved").read_bytes() == b"not published"
