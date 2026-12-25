#!/usr/bin/env python3
"""Exercise genuine mixed AIR/Clang LLVM LTO and ordinary native boundaries."""
import json
import os
import re
import shlex
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

aircc = str(Path(sys.argv[1]).resolve())
clang = shutil.which("clang")
linker = os.environ.get("AIR_TEST_LLVM_LINKER", "lld")
assert linker in ("lld", "mold"), linker
tool = "ld.lld" if linker == "lld" else "mold"
missing = [t for t in ("clang", tool, "objdump", "readelf") if not shutil.which(t)]
if missing:
    print("SKIP: missing", ", ".join(missing))
    sys.exit(77)
analyzer = shutil.which("llvm-bcanalyzer")
fuse = "-fuse-ld=" + linker

AIR = """\
__attribute__((visibility("hidden"))) unsigned clang_leaf(unsigned);
unsigned air_bridge(unsigned x) { return clang_leaf(x) + 37u; }
__attribute__((visibility("hidden")))
unsigned air_leaf(unsigned x) { return (x + 5u) ^ 1431655765u; }
int air_wrap_order(int x) { return x + 9 < x; }
"""
CLANG = """\
__attribute__((visibility("hidden"))) unsigned air_leaf(unsigned);
unsigned clang_bridge(unsigned x) { return air_leaf(x) + 19u; }
__attribute__((visibility("hidden")))
unsigned clang_leaf(unsigned x) { return x * 9u + 12345u; }
"""
MAIN = """\
unsigned air_bridge(unsigned), clang_bridge(unsigned);
int air_wrap_order(int);
static int mismatch(unsigned x) {
  return air_bridge(x) != (x * 9u + 12345u + 37u) ||
         clang_bridge(x) != (((x + 5u) ^ 1431655765u) + 19u);
}
int main(void) {
  unsigned edge[] = {0, 1, 17, 0x7ffffffbu, 0x7fffffffu, 0x80000000u,
                     0xfffffffau, 0xfffffffbu, 0xfffffffeu, 0xffffffffu};
  for (unsigned i = 0; i < sizeof edge / sizeof edge[0]; ++i)
    if (mismatch(edge[i])) return 1;
  unsigned x = 777u;
  for (unsigned i = 0; i < 50000u; ++i) {
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    if (mismatch(x)) return 2;
  }
  if (!air_wrap_order(2147483647) || air_wrap_order(2147483638) ||
      air_wrap_order(-2147483647-1) || air_wrap_order(0)) return 3;
  return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="air-emit-llvm-") as tmp:
    wd = Path(tmp)

    def call(*args, env=None, fail=False):
        result = sp.run(args, cwd=wd, env=env, text=True, capture_output=True, timeout=70)
        if bool(result.returncode) != fail:
            raise AssertionError((args, result.returncode, result.stdout, result.stderr))
        return result.stdout + result.stderr

    def write(name, data):
        (wd / name).write_text(data)

    def check(exe, air_inlined, clang_inlined):
        call(str(wd / exe))
        assert (wd / exe).read_bytes()[:4] == b"\x7fELF", exe
        for bridge, leaf, inlined in (("air_bridge", "clang_leaf", air_inlined),
                                      ("clang_bridge", "air_leaf", clang_inlined)):
            asm = call("objdump", "-d", "--disassemble="+bridge, exe)
            assert "<"+bridge+">:" in asm, asm
            calls = re.findall(r"\b(?:callq?|jmpq?)\b[^\n]*<"+leaf+r"(?:@plt)?>", asm)
            assert bool(calls) != inlined, (exe, bridge, calls, asm)
            if inlined:
                # The bridge should be all scalar instructions, not merely
                # rewritten to a differently named out-of-line thunk.
                assert not re.search(r"\b(?:callq?|jmpq?)\s", asm), asm

    def summary_blocks(path):
        dump = call(analyzer, "-dump", path)
        return re.findall(r"<(FULL_LTO_GLOBALVAL_SUMMARY_BLOCK|GLOBALVAL_SUMMARY_BLOCK)\b", dump)

    write("air.c", AIR)
    write("clang.c", CLANG)
    write("main.c", MAIN)
    write("broken.c", "unsigned broken( {\n")
    # Keep executable roots in a native object: only the two bridge bodies
    # participate in LTO, so both remain available for disassembly.
    call(clang, "-O2", "-fno-lto", "-c", "main.c", "-o", "main.o")

    guard = wd / "tools"
    guard.mkdir()
    log = wd / "clang-argv"
    write("tools/clang", "#!/usr/bin/env python3\n" + f"""
import json, os, sys
args = sys.argv[1:]
with open({str(log)!r}, "a") as out:
    print(json.dumps(args), file=out)
if args != ["--version"]:
    if not any(args[i:i+2] == ["-x", "ir"] for i in range(len(args))) or any(
        x.endswith((".c", ".i")) for x in args
    ):
        sys.exit("AIR delegated something other than LLVM IR assembly: " + repr(args))
os.execv({clang!r}, [{clang!r}, *args])
""")
    (guard / "clang").chmod(0o755)
    for name in ("as", "gcc"):
        write("tools/"+name, "#!/bin/sh\necho unexpected external native tool >&2\nexit 99\n")
        (guard / name).chmod(0o755)
    guarded = dict(os.environ, PATH=str(guard)+os.pathsep+os.environ.get("PATH", ""))

    # AIR emits LLVM syntax before calling any assembler. Validate it through
    # independently installed Clang, then inspect the wrapping instructions.
    call(aircc, "-O2", "-fwrapv", "-S", "-emit-llvm", "air.c", "-o", "air.ll", env=guarded)
    text = (wd / "air.ll").read_text()
    assert 'source_filename = "air.c"' in text, text
    assert 'target triple = "x86_64-unknown-linux-gnu"' in text, text
    assert 'target datalayout = "e-m:e-' in text, text
    leaf_air = r'@(?:"air_leaf"|air_leaf)\('
    leaf_clang = r'@(?:"clang_leaf"|clang_leaf)\('
    assert re.search(r"(?m)^define\b[^\n]*\bi32\s+"+leaf_air, text), text
    assert re.search(r"\bcall\b[^\n]*"+leaf_clang, text), text
    assert re.search(r"\badd\s+i(?:32|64)\b", text) and re.search(r"\bxor\s+i(?:32|64)\b",text), text
    assert not re.search(r"\b(?:nsw|nuw)\b",text), text
    call(clang,"-c","-emit-llvm","-x","ir","air.ll","-o","validated.bc")
    call(aircc, "-S", "-emit-llvm", "broken.c", "-o", "broken.ll", env=guarded, fail=True)
    assert not (wd / "broken.ll").exists()

    call(aircc, "-O2", "-fwrapv", "-c", "air.c", "-o", "air-native.o")
    assert (wd / "air-native.o").read_bytes()[:4] == b"\x7fELF"
    call(clang, "-O2", "-fno-lto", "-c", "clang.c", "-o", "clang-native.o")
    call(clang, fuse, "main.o", "air-native.o", "clang-native.o", "-o", "native-control")
    check("native-control", False, False)

    # Raw non-LTO LLVM bitcode is a useful output too, but doesn't claim a
    # ThinLTO summary merely because its filename ends in .o.
    call(aircc, "-O2", "-fwrapv", "-c", "-emit-llvm", "air.c", "-o", "air-no-lto.bc", env=guarded)
    assert (wd / "air-no-lto.bc").read_bytes()[:4] == b"BC\xc0\xde"
    call(clang, "-S", "-emit-llvm", "air-no-lto.bc", "-o", "roundtrip.ll")
    assert re.search(leaf_air, (wd / "roundtrip.ll").read_text())
    if analyzer:
        assert not summary_blocks("air-no-lto.bc")

    for mode in ("thin", "full"):
        opt = "-flto=" + mode
        air_obj, clang_obj = "air-"+mode+".o", "clang-"+mode+".o"
        call(aircc, "-O2", "-fwrapv", "-c", "-emit-llvm", opt, "air.c", "-o", air_obj, env=guarded)
        call(clang, "-O2", "-c", opt, "clang.c", "-o", clang_obj)
        assert (wd / air_obj).read_bytes()[:4] == b"BC\xc0\xde"
        if analyzer:
            blocks = summary_blocks(air_obj)
            assert summary_blocks(clang_obj) == blocks, (mode, blocks)
            if mode == "thin":
                assert blocks == ["GLOBALVAL_SUMMARY_BLOCK"], blocks
        # The real LTO linker, not the C frontend, performs cross-producer
        # inlining. Test both a Clang-owned and an AIR-owned final link.
        call(clang, "-O2", opt, fuse, "main.o", air_obj, clang_obj, "-o", "clang-"+mode)
        check("clang-"+mode, True, True)
        # No AIR native -flto here: these are LLVM link options. With Mold
        # Clang reports the platform-specific LLVMgold plugin path too.
        host_opts = ["-Wl,-plugin-opt=mcpu=x86-64,-plugin-opt=O2"]
        if mode == "thin":
            host_opts += ["-Wl,-plugin-opt=thinlto"]
        if linker == "mold":
            trace = call(clang, "-###", "-O2", opt, fuse, "main.o", air_obj, clang_obj)
            line = next(x for x in trace.splitlines() if '"-plugin"' in x)
            argv = shlex.split(line)
            host_opts = ["-Xlinker", "-plugin", "-Xlinker", argv[argv.index("-plugin")+1], *host_opts]
        call(aircc, "--air-linker="+clang, fuse, *host_opts,
             "main.o", air_obj, clang_obj, "-o", "air-"+mode)
        check("air-"+mode, True, True)
        # Native ELF is still compatible with the link, but it does not let
        # LLVM see either direction of a call crossing the native boundary.
        call(clang, "-O2", opt, fuse, "main.o", "air-native.o", clang_obj, "-o", "native-"+mode)
        check("native-"+mode, False, False)

    recorded = [json.loads(line) for line in log.read_text().splitlines()]
    serialized = [argv for argv in recorded if argv != ["--version"]]
    assert len(serialized) == 3, recorded
    assert ["-flto=thin", "-flto=full"] == [
        x for argv in serialized for x in argv if x.startswith("-flto=")
    ], recorded
    print(linker+": LLVM text verified; genuine Full/ThinLTO cross-producer inlining both directions")

    # Keep a private string reachable from a Clang module after Thin imports
    # the AIR definition. Assembler-temporary .L names cannot be promoted.
    write("air-message.c", '''
__attribute__((visibility("hidden"))) const char *air_message(void) {
    return "a string lowered by AIR";
}
''')
    write("clang-message.c", '''
__attribute__((visibility("hidden"))) const char *air_message(void);
const char *clang_message(void) { return air_message(); }
''')
    write("native-message.c", '''
#include <string.h>
const char *clang_message(void);
int main(void) {return strcmp(clang_message(),"a string lowered by AIR")!=0;}
''')
    call(aircc,"-O2","-S","-emit-llvm","air-message.c","-o","message.ll")
    ir = (wd / "message.ll").read_text()
    assert '@".air.llvm.local..Lc23_string.' in ir and '@".Lc23_string.' not in ir, ir
    call(aircc,"-O2","-c","-emit-llvm","-flto=thin","air-message.c","-o","air-message.bc")
    call(clang,"-O2","-c","-flto=thin","clang-message.c","-o","clang-message.bc")
    call(clang,"-O2","-c","native-message.c","-o","native-message.o")
    call(clang,"-O2","-flto=thin",fuse,"air-message.bc","clang-message.bc",
         "native-message.o","-o","promoted-string")
    call(str(wd / "promoted-string"))
    bridge = call("objdump","-d","--disassemble=clang_message","promoted-string")
    assert "<clang_message>:" in bridge and "<air_message>" not in bridge, bridge
