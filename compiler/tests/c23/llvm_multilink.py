#!/usr/bin/env python3
"""Real AIR/Clang LTO across five units, with and without indexed archives."""
import os
import re
import shutil
import struct
import subprocess as sp
import sys
import tempfile
from pathlib import Path

tools = {t: shutil.which(t) for t in ("clang", "ld.lld", "llvm-ar", "objdump", "readelf")}
missing = [t for t, path in tools.items() if not path]
if missing:
    required = os.environ.get("AIR_REQUIRE_LLVM_LTO") == "1"
    print(("ERROR" if required else "SKIP") + ": missing LLVM multilink tools: " +
          ", ".join(missing), file=sys.stderr)
    sys.exit(1 if required else 77)
aircc = str(Path(sys.argv[1]).resolve())
clang = tools["clang"]
bc_magic = b"BC\xc0\xde"
elf_magic = b"\x7fELF"
dead_words = (0x739ef219c6a408bd, 0x82bc05ac42d871ef)
dead_names = ("air_ml_dead_fn", "air_ml_dead_data", "clang_ml_dead_fn", "clang_ml_dead_data")
leaf_names = ("air_ml_leaf", "clang_ml_leaf")

sources = {
    "air_entry": """
extern __attribute__((visibility("hidden"))) unsigned clang_ml_leaf(unsigned);
extern __attribute__((visibility("hidden"))) unsigned clang_ml_keep(unsigned);
unsigned air_ml_entry(unsigned x) {
    unsigned y = clang_ml_leaf(x);
    return (y + 3u) ^ clang_ml_keep(x);
}
""",
    "air_leaf": """
volatile unsigned air_ml_live_data = 7u;
__attribute__((visibility("hidden")))
unsigned air_ml_leaf(unsigned x) { return (x + 0xfffffff1u) * 13u + air_ml_live_data; }
__attribute__((visibility("hidden")))
unsigned long air_ml_dead_data = 0x739ef219c6a408bdUL;
__attribute__((visibility("hidden")))
unsigned long air_ml_dead_fn(unsigned long x) { return x * 31UL ^ air_ml_dead_data; }
""",
    "clang_entry": """
extern __attribute__((visibility("hidden"))) unsigned air_ml_leaf(unsigned);
unsigned clang_ml_entry(unsigned x) { return air_ml_leaf(x) ^ 0x97b3cd27u; }
""",
    "clang_leaf": """
volatile unsigned clang_ml_live_data = 11u;
__attribute__((visibility("hidden")))
unsigned clang_ml_leaf(unsigned x) { return (x << 3) + (x ^ 0x746e1302u); }
__attribute__((noinline, visibility("hidden")))
unsigned clang_ml_keep(unsigned x) { return x ^ (clang_ml_live_data + 5u); }
__attribute__((visibility("hidden")))
unsigned long clang_ml_dead_data = 0x82bc05ac42d871efUL;
__attribute__((visibility("hidden")))
unsigned long clang_ml_dead_fn(unsigned long x) { return x * 71UL ^ clang_ml_dead_data; }
""",
    "main": r"""
#include <stdio.h>
extern volatile unsigned air_ml_live_data, clang_ml_live_data;
extern unsigned air_ml_entry(unsigned), clang_ml_entry(unsigned);
static int mismatch(unsigned x, unsigned av, unsigned cv) {
    unsigned cv_leaf = (x << 3) + (x ^ 0x746e1302u);
    unsigned av_leaf = (x + 0xfffffff1u) * 13u + av;
    unsigned keep = x ^ (cv + 5u);
    return air_ml_entry(x) != ((cv_leaf + 3u) ^ keep) ||
           clang_ml_entry(x) != (av_leaf ^ 0x97b3cd27u);
}
int main(int argc, char **argv) {
    (void)argv;
    unsigned av = argc > 1 ? 0xfedcba9u : 7u, cv = argc > 1 ? 0xfffffffdu : 11u;
    air_ml_live_data = av;
    clang_ml_live_data = cv;
    unsigned edge[] = {0, 1, 15, 17, 0x7fffffffu, 0x80000000u, 0xffffffffu};
    for (unsigned i = 0; i < sizeof edge / sizeof edge[0]; ++i)
        if (mismatch(edge[i], av, cv)) return 1;
    unsigned x = 119u;
    for (unsigned i = 0; i < 20000; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        if (mismatch(x, av, cv)) return 2;
    }
    printf("multilink: 20007 inputs; live data %08x %08x\n", av, cv);
    return 0;
}
""",
}

with tempfile.TemporaryDirectory(prefix="air-llvm-multilink-") as tmp:
    wd = Path(tmp)

    def call(*args, expected=0, env=None):
        result = sp.run(args, cwd=wd, env=env, text=True, capture_output=True, timeout=60)
        if result.returncode != expected:
            raise AssertionError((args, result.returncode, result.stdout, result.stderr))
        return result.stdout

    for stem, code in sources.items():
        (wd / (stem + ".c")).write_text(code)
    call(clang, "-O2", "-fno-lto", "-c", "main.c", "-o", "main.o")

    # The only host subprocess allowed during AIR bitcode production is a
    # matching Clang assembling LLVM IR, not compiling any AIR C unit.
    guard = wd / "clang-only-ir"
    guard.write_text("#!/usr/bin/env python3\n" + f"""
import os, sys
args = sys.argv[1:]
if not any(args[i:i+2] == ["-x", "ir"] for i in range(len(args))) or any(
    a.endswith((".c", ".i")) for a in args
):
    sys.exit("AIR delegated a non-IR input to Clang: " + repr(args))
os.execv({clang!r}, [{clang!r}, *args])
""")
    guard.chmod(0o755)
    forbidden = wd / "native-tools"
    forbidden.mkdir()
    for name in ("as", "gcc"):
        tool = forbidden / name
        tool.write_text("#!/bin/sh\necho 'unexpected native tool during AIR IR generation' >&2\nexit 99\n")
        tool.chmod(0o755)
    ir_env = dict(os.environ, PATH=str(forbidden)+os.pathsep+os.environ.get("PATH", ""))

    def is_symbol(name, symbol):
        return symbol == name or symbol.startswith((name + ".", name + "@"))

    def calls(exe, caller):
        asm = call(tools["objdump"], "-d", "--disassemble="+caller, exe)
        assert "<"+caller+">:" in asm, asm
        names = re.findall(r"\b(?:callq?|jmpq?)\s+[^\n<]*<([^>]+)>", asm)
        return [s for s in names if not s.startswith(caller+"+")], asm

    def check(exe, optimized):
        assert call(str(wd/exe)) == "multilink: 20007 inputs; live data 00000007 0000000b\n"
        assert call(str(wd/exe), "modify") == "multilink: 20007 inputs; live data 0fedcba9 fffffffd\n"
        program = (wd/exe).read_bytes()
        assert program[:4] == elf_magic, exe
        symtab = call(tools["readelf"], "--wide", "--syms", exe)
        symbols = [m.group(1) for m in re.finditer(
            r"(?m)^\s*\d+:\s+[\da-fA-F]+\s+\d+\s+\S+\s+\S+\s+\S+\s+\d+\s+(\S+)",
            symtab,
        )]

        def has(name):
            return any(is_symbol(name, sym) for sym in symbols)

        for keep in ("air_ml_entry", "clang_ml_entry", "clang_ml_keep",
                     "air_ml_live_data", "clang_ml_live_data"):
            assert has(keep), (exe, keep, symtab)
        for dead in dead_names:
            assert has(dead) != optimized, (exe, dead, symtab)
        for marker in dead_words:
            # This also observes the actual storage disappearing, not merely
            # out-of-scope symbols being stripped from the ELF symbol table.
            assert (struct.pack("<Q",marker) in program) != optimized, (exe, hex(marker))
        def expect(caller, target, present):
            names, asm = calls(exe, caller)
            assert any(is_symbol(target, n) for n in names) == present, (exe, caller, target, asm)

        expect("air_ml_entry", "clang_ml_leaf", not optimized)
        expect("clang_ml_entry", "air_ml_leaf", not optimized)
        expect("air_ml_entry", "clang_ml_keep", True)
        if optimized:
            names, asm = calls(exe, "air_ml_entry")
            assert all(is_symbol("clang_ml_keep", name) for name in names), asm
            names, asm = calls(exe, "clang_ml_entry")
            assert not names, asm
        # A ThinLTO backend can keep an already selected leaf definition
        # under --no-gc-sections even when the imported call is gone. Do not
        # confuse that policy with a genuinely never-used definition.
        if not optimized:
            for leaf in leaf_names:
                assert has(leaf), (exe, leaf, symtab)

    for mode in ("native", "thin", "full"):
        native = mode == "native"
        flags = ["-fno-lto" if native else "-flto="+mode]
        libraries = {}
        units = []
        for producer in ("air", "clang"):
            members = []
            for part in ("entry", "leaf"):
                src = producer+"_"+part
                obj = mode+"-"+src+".o"
                compiler = aircc if producer == "air" else clang
                ir = compiler == aircc and not native
                emit = ["-emit-llvm", "--air-llvm-clang="+str(guard)] if ir else []
                call(compiler, "-O2", "-c", *flags, *emit, src+".c", "-o", obj,
                     env=ir_env if ir else None)
                assert (wd/obj).read_bytes()[:4] == (elf_magic if native else bc_magic), obj
                if not native and part == "leaf":
                    # The IR handed to LLD contains both dead definitions in
                    # the live member; only link-time DCE should remove them.
                    txt = obj+".ll"
                    call(clang, "-S", "-emit-llvm", "-x", "ir", obj, "-o", txt)
                    prelink = (wd/txt).read_text()
                    fn = producer+"_ml_dead_fn"
                    data = producer+"_ml_dead_data"
                    assert re.search(r'(?m)^define[^\n]*@"?'+fn+r'"?\(', prelink), (obj, prelink)
                    assert re.search(r'(?m)^@"?'+data+r'"?\s*=(?![^\n]*\bexternal\b)[^\n]*\bglobal\b',
                                     prelink), (obj, prelink)
                    # Inspect actual prelink bytes without assuming Clang and
                    # AIR use the same textual spelling for this global.
                    roundtrip = obj+".native"
                    call(clang, "-O0", "-fno-lto", "-c", "-x", "ir", obj, "-o", roundtrip)
                    marker = dead_words[0 if producer == "air" else 1]
                    assert struct.pack("<Q",marker) in (wd/roundtrip).read_bytes(), obj
                members.append(obj)
            library = mode+"-lib"+producer+".a"
            call(tools["llvm-ar"], "rcs", library, *members)
            members_seen = call(tools["llvm-ar"], "t", library).splitlines()
            assert members_seen == members, (library, members_seen)
            libraries[producer] = library
            units.extend(members)

        # Both direct link and archive selection retain the two bridge roots.
        # --no-gc-sections makes the native DCE control meaningful.
        archive_inputs = ["-Wl,--start-group", libraries["air"], libraries["clang"],
                          "-Wl,--end-group"]
        for layout, inputs in (("direct", units), ("archive", archive_inputs)):
            exe = mode+"-"+layout
            call(clang, "-O2", *flags, "-fuse-ld=lld", "-Wl,--no-gc-sections",
                 "main.o", *inputs, "-o", exe)
            check(exe, not native)
    print("AIR/Clang 5-TU multilink: Full/Thin direct + archive runtime, inlining and DCE verified")
