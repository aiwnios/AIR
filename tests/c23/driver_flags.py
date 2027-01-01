#!/usr/bin/env python3
"""Regression checks for driver/frontend option mapping.

Each section pins one audited flag interaction. The script takes the built
aircc path; the frontend is expected next to it.
"""
import os
import subprocess as sp
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]  # .../compiler
CC = os.environ.get("CC", "cc")


def run(cmd, cwd=None, stdin=None, check=True):
    p = sp.run(cmd, cwd=cwd, input=stdin, capture_output=True, text=True)
    if check and p.returncode:
        raise AssertionError(f"command failed: {cmd}\nstdout:{p.stdout}\nstderr:{p.stderr}")
    return p


def aircc(args, cwd, check=True):
    return run([str(AIRCC), *args], cwd=cwd, check=check)


def macros(args, cwd):
    p = aircc([*args, "-dM", "-E", "-x", "c", "/dev/null"], cwd)
    return {line.split()[1] for line in p.stdout.splitlines()
            if line.startswith("#define ")}


def disasm(obj):
    return run(["objdump", "-d", str(obj)]).stdout


def test_march_ignores_host_cpu():
    """-march=NAME must describe the target, not the build host.

    The host CPUID mask is passed as zero here; named levels must still
    resolve. Only -march=native may consume the mask.
    """
    src = r'''
#include "air/isa_features.h"
int main(void) {
    AirIsaFeatures f;
    if (!air_isa_features("haswell", 0, &f)) return 1;
    if (!(f.target_features & AIR_FEATURE_FMA3)) return 2;
    if (!(f.target_features & AIR_FEATURE_AVX2)) return 3;
    if (!(f.target_features & AIR_FEATURE_BMI1)) return 4;
    if (!air_isa_features("x86-64-v2", 0, &f)) return 5;
    if (!(f.target_features & AIR_FEATURE_SSE4_1)) return 6;
    if (!air_isa_features("native", 0, &f)) return 7;
    if (f.use_avx || f.target_features) return 8;
    if (air_isa_features("not-a-cpu", 0, &f)) return 9;
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "probe.c").write_text(src)
        exe = d / "probe"
        run([CC, "-std=c11", f"-I{ROOT / 'include'}", str(d / "probe.c"), "-o", str(exe)])
        run([str(exe)])


def test_march_grants_isa_permissions():
    """-march must authorize the instructions its predefines advertise."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "bmi.c").write_text(
            "#if defined(__BMI__)\n"
            "unsigned f(unsigned x){return __builtin_ia32_tzcnt_u32(x);}\n"
            "#endif\n")
        aircc(["-march=haswell", "-c", "bmi.c", "-o", "bmi.o"], d)

        (d / "fma.c").write_text(
            "#ifdef __FMA__\n"
            "double f(double a,double b,double c){return __builtin_fma(a,b,c);}\n"
            "#endif\n")
        cases = [
            (["-march=haswell", "-mfma", "-fno-math-errno"], True),
            (["-march=haswell", "-fno-math-errno"], True),
            (["-march=haswell", "-mno-fma", "-mfma", "-fno-math-errno"], True),
            (["-march=haswell", "-mfma", "-mno-fma", "-fno-math-errno"], False),
        ]
        for i, (flags, want) in enumerate(cases):
            out = f"fma{i}.o"
            aircc([*flags, "-c", "fma.c", "-o", out], d)
            got = "vfmadd" in disasm(d / out)
            assert got == want, (flags, got)


def test_high_native_target_features():
    """The native CIR descriptor preserves bits above the old uint16 mask."""
    import re
    popcnt, pclmul, gfni = 1 << 21, 1 << 25, 1 << 22
    with tempfile.TemporaryDirectory(prefix="air-flags-high-") as d:
        d=Path(d)
        (d/"t.c").write_text(
            'unsigned f(unsigned x){return x+1;}\n'
            '__attribute__((target("pclmul"))) unsigned on(unsigned x){return x+2;}\n'
            '__attribute__((target("no-pclmul"))) unsigned off(unsigned x){return x+3;}\n')
        def masks(flags):
            aircc([*flags,"-O3","--air-opt-stats","-S","t.c","-o","t.s"],d)
            return {k:int(v,16) for k,v in re.findall(
                r"AIR x64 target (\w+): features=0x([0-9a-f]+)",(d/"t.s").read_text())}
        base=masks(["-march=x86-64"])
        assert not base["f"] & (popcnt|pclmul|gfni)
        assert base["on"]&pclmul and not base["off"]&pclmul
        for level in ("x86-64-v2","x86-64-v3","x86-64-v4"):
            m=masks(["-march="+level])
            assert m["f"]&popcnt and not m["f"]&(pclmul|gfni),m
            assert m["on"]&pclmul and not m["off"]&pclmul,m
        m=masks(["-march=x86-64-v3","-mno-bmi","-mno-bmi2"])
        assert m["f"]&popcnt and not m["f"]&((1<<6)|(1<<7)),m
        m=masks(["-march=x86-64","-mpclmul"])
        assert m["f"]&pclmul and not m["off"]&pclmul,m
        m=masks(["-march=haswell","-mno-pclmul"])
        assert m["f"]&popcnt and not m["f"]&pclmul and m["on"]&pclmul,m
        m=masks(["-march=native","-mno-sse"])
        assert not m["f"]&(gfni|pclmul),m


def test_mno_avx2_and_mno_fma_are_narrow():
    """-mno-avx2 clears AVX2 only; -mno-fma clears __FMA__."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        m = macros(["-march=haswell", "-mno-avx2"], d)
        assert "__AVX__" in m and "__FMA__" in m and "__AVX2__" not in m, m
        m = macros(["-march=haswell", "-mno-fma"], d)
        assert "__FMA__" not in m and "__AVX2__" in m, m
        m = macros(["-mno-fma", "-march=haswell"], d)
        assert "__FMA__" not in m, m  # explicit switches override architecture defaults
        m = macros(["-march=haswell", "-mno-fma", "-mfma"], d)
        assert "__FMA__" in m, m
        m = macros(["-march=haswell", "-mfma", "-mno-fma"], d)
        assert "__FMA__" not in m, m
        m = macros(["-march=haswell", "-mno-bmi"], d)
        assert "__BMI__" not in m and "__BMI2__" in m, m


def test_march_pragma_state():
    """#pragma GCC target push/pop/reset restores -march predefines."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "p.c").write_text(
            "#pragma GCC push_options\n"
            "#pragma GCC target(\"no-fma\")\n"
            "#ifdef __FMA__\n"
            "#error target(no-fma) did not remove __FMA__\n"
            "#endif\n"
            "#pragma GCC pop_options\n"
            "#ifndef __FMA__\n"
            "#error pop_options did not restore __FMA__\n"
            "#endif\n"
            "#pragma GCC target(\"no-bmi\")\n"
            "#ifdef __BMI__\n"
            "#error target(no-bmi) did not remove __BMI__\n"
            "#endif\n"
            "#pragma GCC reset_options\n"
            "#ifndef __BMI__\n"
            "#error reset_options did not restore __BMI__\n"
            "#endif\n"
            "int ok;\n")
        aircc(["-march=haswell", "-c", "p.c", "-o", "p.o"], d)


def test_mno_sse2_keeps_sse():
    """-mno-sse2 disables SSE2, not SSE1 or the x86-64 ABI."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        m = macros(["-mno-sse2"], d)
        assert "__SSE__" in m and "__SSE2__" not in m, m
        m = macros(["-mno-sse"], d)
        assert "__SSE__" not in m and "__SSE2__" not in m, m
        m = macros(["-mno-sse", "-mno-sse2"], d)
        assert "__SSE__" not in m and "__SSE2__" not in m, m
        (d / "dbl.c").write_text("double f(double x){return x+1.0;}\n")
        aircc(["-mno-sse2", "-c", "dbl.c", "-o", "d.o"], d)
        p = aircc(["-mno-sse", "-c", "dbl.c", "-o", "d2.o"], d, check=False)
        assert p.returncode, "expected -mno-sse to reject an SSE return"
        # SSE2-only features stay rejected under -mno-sse2.
        (d / "v.c").write_text(
            "typedef long long V __attribute__((vector_size(16)));\n"
            "V v;\n")
        aircc(["-c", "v.c", "-o", "v.o"], d)
        assert aircc(["-mno-sse2", "-c", "v.c", "-o", "v.o"], d, check=False).returncode
        (d / "b.c").write_text(
            "#if __has_builtin(__builtin_ia32_movntdq)\n#error SSE2 on\n#endif\n")
        aircc(["-mno-sse2", "-fsyntax-only", "b.c"], d)


def test_flto_allowed_without_codegen():
    """-flto must not reject -E, -M, -fsyntax-only or --emit-cir."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int x;\n")
        for args in (["-E", "-flto", "t.c"],
                     ["-M", "-flto", "t.c"],
                     ["-fsyntax-only", "-flto", "t.c"],
                     ["--emit-cir", "-flto", "t.c", "-o", "-"]):
            aircc(args, d)
        assert aircc(["-c", "-flto", "t.c", "-o", "x.o"], d, check=False).returncode
        aircc(["-flto", "-fno-lto", "-c", "t.c", "-o", "x.o"], d)


def test_wno_pedantic_clears_pedantic_errors():
    """-Wno-pedantic must undo an earlier -pedantic-errors."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "p.c").write_text("int f(void){return ({ int x=1; x; });}\n")
        aircc(["-std=c23", "-pedantic-errors", "-Wno-pedantic", "-c", "p.c", "-o", "p.o"], d)
        assert aircc(["-std=c23", "-Wno-pedantic", "-pedantic-errors",
                      "-c", "p.c", "-o", "p.o"], d, check=False).returncode
        aircc(["-std=c23", "-pedantic", "-c", "p.c", "-o", "p.o"], d)


def test_fcommon_is_accepted():
    """-fcommon is a driver-compatibility spelling; it must reach the frontend."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int tentative;\n")
        for args in (["-fcommon"], ["-fno-common", "-fcommon"],
                     ["-fcommon", "-fno-common"], ["-E", "-fcommon"]):
            aircc([*args, "-c", "t.c", "-o", "t.o"], d)


def test_march_i386_is_not_sticky():
    """A later -march= must clear the i386 assembler tuning."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int x;\n")
        (d / "a.s").write_text(".text\n.globl f\nf:\n ret\n")
        aircc(["-march=i386", "-march=x86-64", "-c", "t.c", "-o", "t.o"], d)
        assert aircc(["-march=x86-64", "-march=i386", "-c", "t.c", "-o", "t.o"],
                     d, check=False).returncode
        aircc(["-march=i386", "-m16", "-c", "a.s", "-o", "a.o"], d)


def test_empty_march_and_quiet_preprocess():
    """-march= is invalid; the ISA summary is not printed by -E."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int x;\n")
        p = aircc(["-march=", "-c", "t.c", "-o", "t.o"], d, check=False)
        assert p.returncode and "-march=" in p.stderr, p.stderr
        p = aircc(["-march=haswell", "-E", "t.c"], d)
        assert "-march=haswell" not in p.stderr, p.stderr
        p = aircc(["-march=haswell", "-c", "t.c", "-o", "t.o"], d)
        assert "-march=haswell" in p.stderr, p.stderr


def test_frame_larger_than_switches():
    """-Wno-frame-larger-than disables it; =0 is a real threshold."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "big.c").write_text(
            "int f(void){ volatile char a[256]; a[0]=1; a[255]=2;"
            " return a[0]+a[255]; }\n")
        base = ["-c", "big.c", "-o", "b.o"]
        p = aircc(["-Wframe-larger-than=64", *base], d)
        assert "local frame" in p.stderr, p.stderr
        p = aircc(["-Wframe-larger-than=64", "-Wno-frame-larger-than", *base], d)
        assert "local frame" not in p.stderr, p.stderr
        p = aircc(["-Wno-frame-larger-than", "-Wframe-larger-than=64", *base], d)
        assert "local frame" in p.stderr, p.stderr
        p = aircc(["-Wframe-larger-than=0", *base], d)
        assert "local frame" in p.stderr, p.stderr


def test_positive_m_spellings():
    """-mavx/-mavx2/-msse/-msse2/-fbuiltin cancel their negative forms."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        m = macros(["-mavx2"], d)
        assert "__AVX__" in m and "__AVX2__" in m, m
        m = macros(["-mno-avx2", "-mavx2"], d)
        assert "__AVX2__" in m, m
        m = macros(["-mavx2", "-mno-avx2"], d)
        assert "__AVX__" in m and "__AVX2__" not in m, m
        m = macros(["-mavx2", "-mno-avx"], d)
        assert "__AVX__" not in m and "__AVX2__" not in m, m
        m = macros(["-mavx2", "-mno-avx", "-mavx2"], d)
        assert "__AVX__" in m and "__AVX2__" in m, m
        m = macros(["-march=x86-64", "-mavx2"], d)
        assert "__AVX2__" in m, m
        m = macros(["-mavx2", "-march=x86-64"], d)
        assert "__AVX2__" in m, m  # both GCC and Clang retain explicit -mavx2
        m = macros(["-mno-sse2", "-msse"], d)
        assert "__SSE__" in m and "__SSE2__" not in m, m
        m = macros(["-mno-sse", "-msse2"], d)
        assert "__SSE__" in m and "__SSE2__" in m, m
        (d / "t.c").write_text("int x;\n")
        for flag in ("-mmmx", "-m3dnow", "-m80387", "-mfp-ret-in-387", "-mred-zone"):
            aircc([flag, "-c", "t.c", "-o", "t.o"], d)
        (d / "alloca.c").write_text(
            "void *alloca(unsigned long);\n"
            "void *f(unsigned long n){ return alloca(n); }\n")
        aircc(["-c", "alloca.c", "-o", "default.o"], d)
        aircc(["-fno-builtin", "-c", "alloca.c", "-o", "off.o"], d)
        aircc(["-fno-builtin", "-fbuiltin", "-c", "alloca.c", "-o", "on.o"], d)
        assert (d / "off.o").read_bytes() != (d / "default.o").read_bytes()
        assert (d / "on.o").read_bytes() == (d / "default.o").read_bytes()


def test_icache_layout_off_form():
    """--no-air-icache-layout must reach the frontend and undo an earlier on."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int x;\n")
        p = aircc(["-###", "--air-icache-layout", "--no-air-icache-layout",
                   "-c", "t.c"], d)
        assert "--no-air-icache-layout" in p.stderr, p.stderr
        p = aircc(["-###", "--no-air-icache-layout", "--air-icache-layout",
                   "-c", "t.c"], d)
        assert "--air-icache-layout" in p.stderr, p.stderr


def test_overflow_and_switch_range_warnings_are_forwarded():
    """Positive -Woverflow/-Wswitch-outside-range must reach the frontend."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int x;\n")
        for flag in ("-Woverflow", "-Wswitch-outside-range",
                     "-Wno-overflow", "-Wno-switch-outside-range"):
            p = aircc(["-###", flag, "-c", "t.c"], d)
            assert flag in p.stderr, (flag, p.stderr)


def test_cfg_cleanup_both_spellings():
    """--[no-]air-cfg-cleanup is handled once and reaches the frontend."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int x;\n")
        p = aircc(["-###", "--air-cfg-cleanup", "-c", "t.c"], d)
        assert "--air-cfg-cleanup" in p.stderr, p.stderr
        p = aircc(["-###", "--no-air-cfg-cleanup", "-c", "t.c"], d)
        assert "--no-air-cfg-cleanup" in p.stderr, p.stderr


def test_sysroot_is_cross_only():
    """--sysroot is forwarded for cross targets and rejected on native x86-64."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int x;\n")
        p = aircc(["--sysroot=/nonexistent", "-fsyntax-only", "t.c"], d,
                  check=False)
        assert p.returncode and "--sysroot" in p.stderr, p.stderr
        p = aircc(["-###", "--sysroot=/nonexistent",
                   "--target=aarch64-linux-gnu", "-ffreestanding", "-S",
                   "t.c"], d)
        assert "--sysroot=/nonexistent" in p.stderr, p.stderr


def test_llvm_rejects_isa_selection():
    """Every explicit -m ISA switch is rejected in LLVM emission mode."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int x;\n")
        for flag in ("-march=haswell", "-mavx", "-mavx2", "-mno-avx",
                     "-msse", "-msse2", "-mno-sse2", "-mfma", "-mbmi",
                     "-mmmx", "-m3dnow"):
            p = aircc([flag, "-emit-llvm", "-S", "t.c", "-o", "t.ll"], d,
                      check=False)
            assert p.returncode, (flag, p.stderr)
        aircc(["-emit-llvm", "-S", "t.c", "-o", "t.ll"], d)


def test_explicit_sibling_calls_at_O0():
    """An explicit -foptimize-sibling-calls wins over the -O0 tier default."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "sib.c").write_text("int g(int); int f(int x){ return g(x+1); }\n")
        aircc(["-O0", "-c", "sib.c", "-o", "base.o"], d)
        aircc(["-O0", "-foptimize-sibling-calls", "-c", "sib.c", "-o", "sib.o"], d)
        aircc(["-O0", "-fno-optimize-sibling-calls", "-c", "sib.c", "-o", "nosib.o"], d)
        base = (d / "base.o").read_bytes()
        assert (d / "sib.o").read_bytes() != base
        assert (d / "nosib.o").read_bytes() == base


def test_scoped_mem2reg_is_gated_below_O2():
    """The -O2 tier gate applies even to an explicit --air-c-scoped-mem2reg."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int f(int x){int y=x; y+=1; return y;}\n")
        aircc(["-O0", "-c", "t.c", "-o", "base.o"], d)
        aircc(["-O0", "--air-c-scoped-mem2reg", "-c", "t.c", "-o", "scoped.o"], d)
        assert (d / "scoped.o").read_bytes() == (d / "base.o").read_bytes()


def test_mabi_custom_profiles_are_cli_rejected():
    """aircc accepts ABI presets only; key=value profiles are library-only."""
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "t.c").write_text("int x;\n")
        for preset in ("sysv", "ms"):
            aircc([f"-mabi={preset}", "-fsyntax-only", "t.c"], d)
        for spec in ("sysv,red-zone=0", "ms,int-args=3", "sysv,arch=aarch64"):
            p = aircc([f"-mabi={spec}", "-fsyntax-only", "t.c"], d, check=False)
            assert p.returncode and "expects sysv or ms" in p.stderr, (spec, p.stderr)


def main():
    global AIRCC, FRONTEND
    aircc = Path(sys.argv[1]).resolve()
    if not aircc.exists():
        print("aircc not found", aircc)
        return 77
    AIRCC = aircc
    FRONTEND = aircc.with_name("airc23-fe")
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_") and callable(v)]
    for t in tests:
        t()
        print(f"ok {t.__name__}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
