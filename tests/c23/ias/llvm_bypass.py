#!/usr/bin/env python3
"""Check that AIR LLVM emission never enters either native assembler route."""
import json
import os
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

required = os.environ.get("AIR_REQUIRE_IAS_LTO") == "1"
clang = shutil.which("clang")
strace = shutil.which("strace")
missing = [t for t in ("clang", "ld.lld") if not shutil.which(t)]
if required and not strace:
    missing.append("strace")
if missing:
    print(("ERROR" if required else "SKIP") + ": missing IAS/LLVM bypass tools: " +
          ", ".join(missing), file=sys.stderr)
    sys.exit(1 if required else 77)

aircc = str(Path(sys.argv[1]).resolve())
internal = "aircc (integrated assembler):"
poison = "IAS_LLVM_TEST: external assembler entered"
bc_magic = b"BC\xc0\xde"
elf_magic = b"\x7fELF"

with tempfile.TemporaryDirectory(prefix="air-ias-llvm-") as tmp:
    wd = Path(tmp)

    def call(args, *, fail=False, env=None):
        p = sp.run(args, cwd=wd, env=env, text=True, capture_output=True, timeout=60)
        if bool(p.returncode) != fail:
            raise AssertionError((args, p.returncode, p.stdout, p.stderr))
        return p

    check_trace = bool(strace and sp.run(
        [strace, "-qq", "-e", "trace=execve,execveat", "-o", str(wd/"ptrace"), "--",
         shutil.which("true") or "/bin/true"],
        text=True, capture_output=True, timeout=15,
    ).returncode == 0)
    if required and not check_trace:
        raise AssertionError("mandatory IAS/LLVM gate cannot trace execve on this host")
    if not check_trace:
        print("IAS/LLVM bypass: strace unavailable; using calibrated driver diagnostics and poison")

    def executable(name, data):
        p = wd / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(data)
        p.chmod(0o755)
        return p

    marker = wd / "entered-as"
    fake_as = executable("poison/as", f"""#!/bin/sh
echo hit >> '{marker}'
echo '{poison}' >&2
exit 87
""")
    guard_env = dict(os.environ, AIRCC_AS=str(fake_as),
                     PATH=str(fake_as.parent)+os.pathsep+os.environ.get("PATH", ""))

    argv_log = wd / "clang-invocations"
    clang_ir = executable("clang-only-ir", "#!/usr/bin/env python3\n" + f"""
import json, os, sys
from pathlib import Path
args = sys.argv[1:]
sources = [s for s in args if s.endswith(".ll")]
if ("-c" not in args or "-emit-llvm" not in args or args.count("-x") != 1
        or args[args.index("-x")+1:args.index("-x")+2] != ["ir"]
        or any(s.endswith((".c", ".i", ".s", ".S")) for s in args)
        or len(sources) != 1 or not Path(sources[0]).is_file()):
    sys.exit("AIR delegated something other than existing LLVM IR: " + repr(args))
with open({str(argv_log)!r}, "a") as out:
    print(json.dumps(args), file=out)
os.execv({clang!r}, [{clang!r}, *args])
""")

    def records():
        return [json.loads(s) for s in argv_log.read_text().splitlines()] if argv_log.exists() else []

    def air(args, tag, *, fail=False):
        cmd = [aircc, "-v", *args]
        trace = wd / (tag+".trace")
        if check_trace:
            cmd = [strace, "-qq", "-f", "-s", "4096", "-e", "trace=execve,execveat",
                   "-o", str(trace), "--", *cmd]
        p = call(cmd, fail=fail, env=guard_env)
        if not check_trace:
            return p.stderr, []
        lines = trace.read_text()
        paths = re.findall(r'\bexecve(?:at)?\((?:[^,"]+,\s*)?"([^"]+)"', lines)
        assert any(Path(path).name == "airc23-fe" for path in paths), lines
        executed_as = [path for path in paths if
                       re.search(r"(?:^|-)as(?:-[\d.]+)?$", Path(path).name)
                       or Path(path).name in ("as-new", "llvm-mc")]
        if '"-cc1as"' in lines:
            executed_as.append("Clang -cc1as")
        return p.stderr, executed_as

    (wd/"probe.c").write_text("""
unsigned ias_llvm_probe(unsigned x, unsigned y) { return ((x * 9u) ^ y) + 11u; }
""")
    # Positive and negative calibration: on this same binary, native -c must
    # either leave the IAS diagnostic or reach the poisoned external tool.
    diag, reached = air(["-fintegrated-as", "-c", "probe.c", "-o", "native.o"], "native-ias")
    assert (internal in diag or "--emit-air-obj" in diag) and not reached and not marker.exists(), (diag, reached)
    assert (wd/"native.o").read_bytes()[:4] == elf_magic
    diag, reached = air(["-fno-integrated-as", "-c", "probe.c", "-o", "forbidden.o"],
                        "native-external", fail=True)
    assert internal not in diag and poison in diag and marker.read_text() == "hit\n", diag
    if check_trace:
        assert str(fake_as) in reached, reached
    assert not (wd/"forbidden.o").exists()
    marker.unlink()

    (wd/"main.c").write_text(r"""
#include <stdio.h>
extern unsigned ias_llvm_probe(unsigned, unsigned);
int main(int argc, char **argv) {
    (void)argv;
    unsigned x = argc > 1 ? 0x7fffffffu : 0xffffffffu;
    unsigned y = argc > 1 ? 0x73582119u : 7u;
    unsigned want = ((x * 9u) ^ y) + 11u;
    if (ias_llvm_probe(x, y) != want) return 1;
    puts("IAS/LLVM ABI OK");
    return 0;
}
""")
    call([clang, "-O2", "-fno-lto", "-c", "main.c", "-o", "main.o"])

    def link_run(tag, obj, mode):
        assert (wd/obj).read_bytes()[:4] == bc_magic, obj
        exe = wd / tag
        call([clang, "-O2", "-fuse-ld=lld", "-flto="+mode, "main.o", obj, "-o", str(exe)])
        assert exe.read_bytes()[:4] == elf_magic, exe
        for args in ([], ["second"]):
            assert call([str(exe), *args]).stdout == "IAS/LLVM ABI OK\n"

    def no_native_assembler(args, tag):
        diag, reached = air(args, tag)
        assert "--emit-llvm-ir" in diag and internal not in diag and poison not in diag, diag
        assert not reached and not marker.exists(), reached

    text = []
    for select in ("-fintegrated-as", "-fno-integrated-as"):
        tag = "with-ias" if select.startswith("-fi") else "without-ias"
        common = [select, "-O2", "-emit-llvm", "--air-llvm-clang="+str(clang_ir)]
        ll = tag+".ll"
        before = records()
        no_native_assembler([*common, "-S", "probe.c", "-o", ll], tag+"-text")
        assert records() == before, "textual LLVM output must not invoke Clang"
        ir = (wd/ll).read_text()
        assert re.search(r'(?m)^define\b[^\n]*@"?ias_llvm_probe"?\(', ir), ir
        text.append(ir)
        rebuilt = tag+"-text.o"
        call([clang, "-x", "ir", "-c", "-emit-llvm", ll, "-o", rebuilt])
        link_run(tag+"-text-run", rebuilt, "full")
        for mode in ("thin", "full"):
            obj = tag+"-"+mode+".o"
            before = len(records())
            no_native_assembler([*common, "-c", "-flto="+mode, "probe.c", "-o", obj], tag+"-"+mode)
            seen = records()
            assert len(seen) == before+1 and "-flto="+mode in seen[-1], seen
            link_run(tag+"-"+mode+"-run", obj, mode)
    assert text[0] == text[1], "the native assembler selector changed textual LLVM output"
    print("AIR LLVM text/Full/Thin bitcode bypass both native assemblers under both selectors")
