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

def direct_plan_ok(plan, frontend, linker):
    # The default path hands C to the frontend once and gets an ELF object
    # back: no textual assembly and no external assembler row.
    rows = [shlex.split(line) for line in plan.decode().splitlines() if line.strip()]
    return (len(rows) == 2 and all(rows) and
            Path(rows[0][0]).resolve() == Path(frontend).resolve() and
            "--emit-air-obj" in rows[0][1:] and "--emit-air-asm" not in rows[0][1:] and
            Path(rows[1][0]).resolve() == Path(linker).resolve() and
            not any(Path(arg).suffix in (".ll", ".bc", ".s") for row in rows for arg in row[1:]))

def check_debug_and_exception_flags(run, frontend, work, env):
    def direct(*args, expect=True):
        cmd = [str(frontend), *args]
        p = sp.run(cmd, cwd=work, env=env, capture_output=True)
        assert (p.returncode == 0) == expect, (cmd, p.stderr)
        return p

    def debug_warning(result, first):
        lines = result.stderr.splitlines()
        assert len(lines) == 1 and b"warning:" in lines[0] and first.encode() in lines[0], lines

    for invoke, stage in ((run, "-S"), (direct, "--emit-air-asm")):
        args = (stage, "-o", "-", "main.c")
        plain = invoke(*args)
        dbg = invoke("-g", *args)
        assert not plain.stderr and not dbg.stderr and plain.stdout != dbg.stdout
        for flags in (("-fno-instrument-functions",), ("-fno-exceptions",), ("-fexceptions", "-fno-exceptions"), ("-g", "-g0")):
            quiet = invoke(*flags, *args)
            assert not quiet.stderr and quiet.stdout == plain.stdout
        assert b"unsupported" in invoke("-finstrument-functions", *args, expect=False).stderr
        for flags in (("-fexceptions",), ("-fno-exceptions", "-fexceptions")):
            fail = invoke(*flags, *args, expect=False)
            assert not fail.stdout and b"exception handling is unsupported: -fexceptions" in fail.stderr
        for flag in ("-g1", "-g2", "-g3", "-ggdb", "-ggdb0", "-ggdb1", "-ggdb2", "-ggdb3",
                     "-gdwarf", "-gdwarf-2", "-gdwarf-3", "-gdwarf-4", "-gdwarf-5",
                     "-gline-tables-only", "-gmlt"):
            ignored = invoke(flag, *args)
            debug_warning(ignored, flag)
            assert ignored.stdout == plain.stdout
        keep = invoke("-g", "-g1", "-g3", "-Werror", *args)
        debug_warning(keep, "-g1")
        assert keep.stdout == dbg.stdout
        disable = invoke("-g", "-g3", "-g0", "-ggdb2", *args)
        debug_warning(disable, "-g3")
        assert disable.stdout == plain.stdout
        assert b"unsupported" in invoke("-g4", *args, expect=False).stderr
        macros = invoke("-fno-exceptions", "-E", "-dM", "main.c")
        assert not macros.stderr and b"__EXCEPTIONS" not in macros.stdout

    # The driver accepts an explicit reflection opt-out; it is the default and
    # must not change the emitted code.
    plain = run("-S", "-o", "-", "main.c")
    quiet = run("-fno-reflection", "-S", "-o", "-", "main.c")
    assert not quiet.stderr and quiet.stdout == plain.stdout
    (work / "compat.rsp").write_text('-fexceptions -fno-exceptions -g3 -g3 "first file.c" main.c\n')
    linked = run("@compat.rsp", "-o", "compat")
    debug_warning(linked, "-g3")
    sp.run([work / "compat"], cwd=work, check=True)
    kept = work / "compat-kept.o"
    kept.write_bytes(b"untouched")
    failed = run("--air-fe=/no/such/frontend", "-fexceptions", "-c", "main.c", "-o", kept, expect=False)
    assert b"exception handling is unsupported: -fexceptions" in failed.stderr
    assert kept.read_bytes() == b"untouched"
    assert "-fno-exceptions" not in run("-###", "-fno-exceptions", "main.c").stderr.decode()


def check_quote_paths(run, work, gcc):
    for name in ("q1", "q2", "i", "s", "source"):
        (work/name).mkdir()
    (work/"source"/"local.h").write_text("LocalFirst\n#include_next <local.h>\n")
    (work/"q1"/"local.h").write_text("QuoteAfterLocal\n")
    (work/"q1"/"ordered.h").write_text(
        "QuoteFirst\n#if __has_include_next(<ordered.h>)\n#include_next <ordered.h>\n#endif\n")
    (work/"q2"/"ordered.h").write_text("QuoteSecond\n#include_next <ordered.h>\n")
    (work/"i"/"ordered.h").write_text("Ordinary\n#include_next <ordered.h>\n")
    (work/"s"/"ordered.h").write_text("System\n")
    (work/"q1"/"only.h").write_text("QuoteOnly\n")
    (work/"source"/"q.c").write_text('#include "local.h"\n#if __has_include(<only.h>)\n#error quote directory is not an angle search path\n#endif\n#if !__has_include("only.h")\n#error quote directory missing\n#endif\n#include "only.h"\n#include "ordered.h"\n#include <ordered.h>\n')
    opts=("-nostdinc", "-I", "i", "-isystem", "s", "-iquoteq1", "-iquote", "q2")
    flags=("-E", "-P", *opts, "source/q.c")
    observed=run(*flags).stdout.split()
    oracle=sp.run([gcc,*flags],cwd=work,capture_output=True,check=True).stdout.split()
    assert observed == oracle == [b"LocalFirst",b"QuoteAfterLocal",b"QuoteOnly",
                                  b"QuoteFirst",b"QuoteSecond",b"Ordinary",b"System",
                                  b"Ordinary",b"System"], observed
    deps=run("-MM", *opts, "source/q.c").stdout
    assert b"q1/ordered.h" in deps and b"q2/ordered.h" in deps and b"s/ordered.h" not in deps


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
        target_source = b"""
#if !defined(__ELF__) || !defined(__x86_64__) || defined(__GNUC__)
#error wrong target or GNU compatibility override
#endif
#if __INT32_MAX__ != 2147483647 || __UINT32_MAX__ != 4294967295U
#error incorrect 32-bit target limits
#endif
_Static_assert(__INTPTR_MAX__ == __INT64_MAX__);
_Static_assert(__UINTPTR_MAX__ == __UINT64_MAX__);
_Static_assert(_Generic(__INT64_MAX__, long:1));
_Static_assert(_Generic(__UINT64_MAX__, unsigned long:1));
_Static_assert(_Generic((__INT_FAST64_TYPE__)0, long:1));
_Static_assert(_Generic((__UINT_FAST64_TYPE__)0, unsigned long:1));
#define CHECK_TYPE(F,N,S,U) \
  _Static_assert(_Generic((__INT_##F##N##_TYPE__)0, S:1)); \
  _Static_assert(_Generic((__UINT_##F##N##_TYPE__)0, U:1))
CHECK_TYPE(LEAST,8,signed char,unsigned char);
CHECK_TYPE(LEAST,16,short,unsigned short);
CHECK_TYPE(LEAST,32,int,unsigned int);
CHECK_TYPE(LEAST,64,long,unsigned long);
CHECK_TYPE(FAST,8,signed char,unsigned char);
CHECK_TYPE(FAST,16,long,unsigned long);
CHECK_TYPE(FAST,32,long,unsigned long);
CHECK_TYPE(FAST,64,long,unsigned long);
_Static_assert(__INT_FAST16_WIDTH__ == 64 && __INT_LEAST16_WIDTH__ == 16);
_Static_assert(__INT_FAST16_MAX__ == __INT64_MAX__ && __UINT_FAST32_MAX__ == __UINT64_MAX__);
_Static_assert(__INT_LEAST8_MAX__ == 127 && __UINT_LEAST16_MAX__ == 65535);
"""
        run("-fgnuc-version=0", "-nostdinc", "-fsyntax-only", "-x", "c", "-", src=target_source)
        run("-fgnuc-version=0", "-U__ELF__", "-E", "-x", "c", "-", expect=False,
            src=b"#ifndef __ELF__\n#error explicit override\n#endif\n")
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
        split = run("-ffunction-sections", "-fdata-sections", *args, src=section_source).stdout
        for sec in (b".text.f", b".text.g", b".data.a", b".data.b"):
            assert sec in split and sec not in grouped, (sec,split)
        assert run("-ffunction-sections", "-fdata-sections", "-fno-function-sections",
                   "-fno-data-sections", *args, src=section_source).stdout == grouped
        explicit = b"""
int use_data=42;
int discard_data=99;
int discard_fn(void) { return discard_data; }
int custom_fn(void) __attribute__((section(".text.custom")));
int custom_fn(void) { return use_data; }
const int *const ptr __attribute__((used))=&use_data;
_Thread_local int tls0, tls1=7;
int main(void) { return custom_fn()!=42 || tls0+tls1!=7; }
"""
        run("-ffunction-sections", "-fdata-sections", "-c", "-o", "sections.o",
            "-x", "c", "-", src=explicit)
        shdr = sp.check_output(["readelf", "-SW", "sections.o"], cwd=work)
        for sec in (b".text.custom", b".data.rel.ro.ptr", b".tbss.tls0", b".tdata.tls1"):
            assert sec in shdr, (sec,shdr)
        assert b".text.custom_fn" not in shdr
        run("-Wl,--gc-sections", "sections.o", "-o", "sections")
        sp.run([work/"sections"], check=True)
        syms = sp.check_output(["nm", "sections"], cwd=work)
        assert b"discard_fn" not in syms and b"discard_data" not in syms and b"custom_fn" in syms
        wrap_source = b"""
static int gt(int n) { return n+1 > n; }
static long inc(long n) { return n+1; }
static int sub(int n) { return n-1; }
static int mul(int n) { return n*2; }
static __int128 mulwide(__int128 n) { return n*2; }
int main(void) {
    volatile int hi=2147483647;
    volatile int lo=-2147483647-1;
    volatile long high=9223372036854775807L;
    volatile __int128 wide=(((__int128)1)<<126)-1;
    wide=wide*2+1;
    return gt(hi) || sub(lo)!=hi || mul(hi)!=-2 ||
      inc(high)!=(-9223372036854775807L-1) || mulwide(wide)!=-2;
}
"""
        for opt in ("-O0", "-Os", "-O2"):
            run(opt, "-fwrapv", "-x", "c", "-", "-o", "wrap", src=wrap_source)
            sp.run([work/"wrap"], cwd=work, check=True)
        run("-fwrapv", "-fsyntax-only", "-x", "c", "-", expect=False,
            src=b"_Static_assert(2147483647+1==(-2147483647-1));\n")
        check_quote_paths(run, work, gcc)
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
        assert direct_plan_ok(plan, frontend, link), plan
        plan = run("-###", "-fno-integrated-as", "main.c").stderr
        assert native_plan_ok(plan, frontend, link), plan
        check_debug_and_exception_flags(run, frontend, work, env)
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
            "unsigned long f(unsigned long *p,unsigned long x,unsigned long y,unsigned long z) { "
            "unsigned long a=p[0]+p[1], b=p[2]*p[3], c=p[4]^p[5], d=p[6]-p[7]; "
            "return a+b+c+d+x+y+z; }\n")
        def direct(*flags):
            return sp.run([str(frontend), *flags, "--emit-air-asm", "schedule.c"],
                          cwd=work, env=env, check=True, capture_output=True).stdout
        for level, mode in [("-O1", "fast"), ("-O2", "egraph"), ("-O3", "egraph")]:
            assert direct(level) == direct(level, "--air-schedule="+mode)
        # egraph and full can legitimately coincide when saturation rewrites nothing;
        # fast is the mode that always differs from the optimized schedules.
        assert direct("-O2", "--air-schedule=fast") != direct("-O2", "--air-schedule=egraph")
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
