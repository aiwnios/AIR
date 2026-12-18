#!/usr/bin/env python3
"""Exercise the standalone frontend and AIR driver with no Clang executable."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess as sp
import sys
import tempfile

def native_plan_ok(plan, frontend, linker):
    # -### prints shell-quoted argv, one command per line.  Parent names are
    # not executables: e.g. /work/clang tests/airc23-fe is a native frontend.
    rows = [shlex.split(line) for line in plan.decode().splitlines() if line.strip()]
    return (len(rows) == 3 and all(rows) and
            Path(rows[0][0]).resolve() == Path(frontend).resolve() and
            "--emit-air-asm" in rows[0][1:] and rows[1][:2] == ["as", "--64"] and
            Path(rows[2][0]).resolve() == Path(linker).resolve() and
            not any(Path(arg).suffix in (".ll", ".bc") for row in rows for arg in row[1:]))

def main(compiler):
    compiler = str(Path(compiler).absolute())
    assert Path(compiler).read_bytes()[:4] == b"\x7fELF", "aircc must be a native ELF driver"
    with tempfile.TemporaryDirectory(prefix="aircc-native-test-") as directory:
        work = Path(directory)
        tools = work / "tools"
        tools.mkdir()
        trace = work / "trace"
        gcc = shutil.which("gcc")
        if not gcc:
            raise RuntimeError("GCC host link driver missing")
        for bad in ("clang", "clang-23", "clang++", "cc", "cpp", "airc", "llvm2air.py", "llc"):
            trap = tools / bad
            trap.write_text('#!/bin/sh\necho "$0 $*" >>"$TRACE"\nexit 99\n')
            trap.chmod(0o755)
        link = tools / "link"
        # This is intentionally a real GCC link invocation, not a mock linker.
        link.write_text(
            '#!/bin/sh\nprintf "%s\\n" "$@" >>"$TRACE.link"\n'
            'for arg do case "$arg" in *.c|*.i|-x) exit 99;; esac; done\n'
            'exec "$REAL_GCC" "$@"\n')
        link.chmod(0o755)
        env = dict(os.environ, PATH=f"{tools}:{os.environ['PATH']}", CLANG=str(tools/"clang"),
                   AIRCC_LINKER=str(link), REAL_GCC=gcc, TRACE=str(trace), AIRCC_PYTHON="/no/python")
        count = 0

        def run(*args, src=None, expect=True):
            nonlocal count
            cmd = [compiler, *map(str, args)]
            p = sp.run(cmd, input=src, cwd=work, env=env, capture_output=True)
            if (p.returncode == 0) != expect:
                raise AssertionError(f"{cmd}: {p.returncode}\n{p.stderr.decode()}")
            count += 1
            return p

        (work/"value.h").write_text('#define OFFSET 2\n')
        (work/"first file.c").write_text(
            '#include "value.h"\n'
            'int offset = OFFSET; int twice(int x) { return x * 2 + offset; }\n')
        (work/"main.c").write_text(
            'int twice(int x); int main(void) { return twice(20)!=42; }\n')
        run("-std=c23", "-fsyntax-only", "main.c")
        run("-std=c23", "-fsyntax-only", "-x", "c", "-", src=b"int f(void) { return;\n",
            expect=False)
        assert b"offset = 2" in run("-E", "-P", "first file.c").stdout
        cet_source = b"#ifdef __CET__\n#error no CET expected\n#endif\nint f(void) { return 7; }\n"
        for stage in ("-E", "-S"):
            args = (stage, "-P", "-o", "-", "-x", "c", "-")
            assert run("-fcf-protection=none", *args, src=cet_source).stdout == run(*args, src=cet_source).stdout
        for flag in ("-fcf-protection", "-fcf-protection=branch", "-fcf-protection=return",
                     "-fcf-protection=full", "-fcf-protection=check"):
            assert b"unsupported" in run(flag, "-c", "main.c", expect=False).stderr
        section_source = b"int a=1,b=2; int f(void){return a;} int g(void){return b;}\n"
        args = ("-O2", "-S", "-o", "-", "-x", "c", "-")
        grouped = run(*args, src=section_source).stdout
        assert b".ident " not in grouped and b".ident\t" not in grouped
        assert run("-fno-ident", *args, src=section_source).stdout == grouped
        assert b"unsupported option: -fident" in run("-fident", *args, src=section_source,
                                                     expect=False).stderr
        assert run("-fno-function-sections", "-fno-data-sections", *args,
                   src=section_source).stdout == grouped
        for flag in ("-ffunction-sections", "-fdata-sections"):
            assert b"unsupported" in run(flag, *args, src=section_source, expect=False).stderr
        assert b"value.h" in run("-M", "first file.c").stdout
        run("-MM", "-MF", "deps.d", "-MT", "wanted", "-MP", "first file.c")
        assert "wanted: " in (work/"deps.d").read_text()
        assert b"one\\ target other:" in run("-M", "-MQ", "one target", "-MT", "other",
                                                "first file.c").stdout
        run("-MD", "-c", "first file.c", "-o", "output file.o")
        assert "output\\ file.o:" in (work/"output file.d").read_text()
        assert "value.h:" in (work/"deps.d").read_text()
        (work/"args.rsp").write_text(
            '-std=c23 -MMD -MF here.d -MT "my object" -c "first file.c" -o first.o\n')
        run("@args.rsp")
        (work/"cycle.rsp").write_text('@nested.rsp')
        (work/"nested.rsp").symlink_to('cycle.rsp')
        assert b"recursive response" in run("@cycle.rsp", expect=False).stderr
        # Compiler output must be relocatable without shell evaluation.
        run("--emit-cir", "-o", "-", "-x", "c", "-", src=b"int f(void) { return 7; }")
        assert b"x86_64" in run("-dumpmachine").stdout
        assert "value.h" in (work/"here.d").read_text()
        assert (work/"first.o").read_bytes().startswith(b"\x7fELF")
        run("--emit-cir", "main.c", "-o", "main.cir")
        assert (work/"main.cir").read_text().startswith("c23-cir 1\nfunction @main(")
        run("-emit-llvm", "main.c", "-o", "main.ll", expect=False)
        assert not (work/"main.ll").exists()
        run("-O2", "main.c", "first.o", "-o", "mixed")
        sp.run([work/"mixed"], cwd=work, check=True)
        run("main.c", "first file.c", "-o", "two_tu")
        sp.run([work/"two_tu"], cwd=work, check=True)
        asm = run("-S", "-o", "-", "first file.c").stdout
        assert (b'twice:' in asm or b'"twice":' in asm) and b'.byte' in asm
        asm_source = br"""
#ifndef __ASSEMBLER__
#error expected assembler preprocessor mode
#endif
.text
.macro foo user, UPPER
#define LABEL(x) L_ ## x
LABEL(\user):
movl $\user, \
     \UPPER
.endm
foo 3, %eax
"""
        (work/"macro.S").write_bytes(asm_source)
        gcc_asm = sp.check_output([gcc, "-E", "-P", "macro.S"], cwd=work)
        assert run("-E", "-P", "macro.S").stdout.split() == gcc_asm.split()
        assert run("-E", "-P", "-x", "assembler-with-cpp", "-", src=asm_source).stdout.split() == gcc_asm.split()
        run("-c", "macro.S", "-o", "macro.o")
        assert b"malformed universal character name" in run(
            "-E", "-x", "c", "-", src=br"\user", expect=False).stderr
        (work/"ordinary.s").write_bytes(asm)
        run("-c", "ordinary.s", "-o", "rebuilt.o")
        run("rebuilt.o", "main.c", "-o", "rebuilt")
        sp.run([work/"rebuilt"], cwd=work, check=True)
        (work/"kept.o").write_bytes(b"untouched")
        run("--air-fe=/no/such/C/frontend", "-c", "main.c", "-o", "kept.o", expect=False)
        assert (work/"kept.o").read_bytes() == b"untouched"
        (work/"forgery.o").write_text("int main() { return 0; }\n")
        before = (work/"trace.link").read_bytes()
        run("forgery.o", expect=False)
        assert (work/"trace.link").read_bytes() == before
        run("-flto", "main.c", expect=False)
        run("-m32", "-c", "main.c", expect=False)
        plan = run("-###", "main.c").stderr
        frontend = Path(compiler).resolve().with_name("airc23-fe")
        assert native_plan_ok(plan, frontend, link), plan
        # Optimized C keeps its e-graph default; full skips only saturation.
        # Explicit modes win independently of -O argument order; last mode wins.
        for flags, mode in [
            ([], "fast"), (["-O1"], "fast"), (["-O2"], "egraph"), (["-O3"], "egraph"),
            (["-Os"], "fast"), (["-O2", "-Og"], "fast"),
            (["--air-schedule=egraph", "-O2"], "egraph"),
            (["-O2", "--air-schedule=egraph", "--air-schedule=full"], "full"),
            (["--air-schedule=fast", "-O3"], "fast"),
        ]:
            cmd = shlex.split(run("-###", *flags, "-S", "main.c").stderr.decode().strip())
            assert [v for v in cmd if v.startswith("--air-schedule=")] == ["--air-schedule="+mode]
        assert b"--air-schedule expects" in run("--air-schedule=bogus", "-S", "main.c", expect=False).stderr
        # The frontend is also a standalone entry point, not just a driver child.
        (work/"schedule.c").write_text(
            "unsigned long f(unsigned long x,unsigned long y,unsigned long z) { "
            "return (((x+y)+z)+x)+y+(z<<2); }\n")
        def direct(*flags):
            return sp.run([str(frontend), *flags, "--emit-air-asm", "schedule.c"],
                          cwd=work, env=env, check=True, capture_output=True).stdout
        for level, mode in [("-O1", "fast"), ("-O2", "egraph"), ("-O3", "egraph")]:
            assert direct(level) == direct(level, "--air-schedule="+mode)
        assert direct("-O2", "--air-schedule=egraph") != direct("-O2", "--air-schedule=full")
        assert direct("-O2", "--air-schedule=egraph", "--air-schedule=full") == direct("-O2", "--air-schedule=full")
        # Canaries: tolerate names in directory components, never extra tools,
        # substituted frontends, or an LLVM operand (even at end of line).
        fake = b"'/safe/clang qa/airc23-fe' --emit-air-asm main.c\nas --64 x.s\n/link x.o\n"
        assert native_plan_ok(fake, "/safe/clang qa/airc23-fe", "/link")
        for bad in (fake.replace(b"airc23-fe", b"clang-23"), fake + b"llvm2air.py x\n",
                    fake.replace(b"main.c", b"main.ll"), fake.replace(b"x.o", b"x.bc")):
            assert not native_plan_ok(bad, "/safe/clang qa/airc23-fe", "/link"), bad
        assert not trace.exists(), trace.read_text() if trace.exists() else ""
        print(f"{count} standalone driver invocations and 3 AIR executables passed with host C compilers trapped")

if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: native_driver_test.py /path/to/aircc")
    main(sys.argv[1])
