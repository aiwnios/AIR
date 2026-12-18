#!/usr/bin/env python3
"""Compile GNU extensions under distinct normal/pedantic/error diagnostic modes."""

import argparse
from pathlib import Path
import subprocess as sp
import tempfile

CASES = {
    "omitted": ("int f(int x) { return x ?: 42; }", "omitting the middle term"),
    "range_init": ("int a[3] = {[0 ... 2] = 4};", "range of elements"),
    "empty_record": ("struct S {};", "has no members"),
    "nonobject_size": ("int n = sizeof (void);", "invalid application"),
    "stmt_expr": ("int f(void) { return ({ int x = 1; x; }); }", "braced-groups"),
    "case_range": (
        "int f(int x) { switch (x) { case 1 ... 5: return 1; default: return 0; }}",
        "switch statements",
    ),
}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--cc", required=True)
    a = p.parse_args()
    with tempfile.TemporaryDirectory() as d:
        src = Path(d) / "case.c"

        def tests(code, *flags):
            src.write_text(code + "\n")
            return sp.run(
                [
                    a.cc,
                    "-std=gnu23",
                    "-fsyntax-only",
                    "-fdiagnostics-plain-output",
                    *flags,
                    str(src),
                ],
                capture_output=True,
                text=True,
                timeout=10,
            )

        for name, (code, part) in CASES.items():
            for flags, kind in [
                ((), None),
                (("-pedantic",), "warning"),
                (("-Wpedantic",), "warning"),
                (("-pedantic-errors",), "error"),
                (("-pedantic", "-Werror"), "error"),
                (("-pedantic", "-Wno-pedantic"), None),
                (("-pedantic", "-w"), None),
            ]:
                result = tests(code, *flags)
                assert bool(result.returncode) == (kind == "error"), (
                    name,
                    flags,
                    result,
                )
                if kind:
                    assert f"{kind}:" in result.stderr and part in result.stderr, (
                        name,
                        flags,
                        result.stderr,
                    )
                else:
                    assert not result.stderr, (name, flags, result.stderr)
        for code in (
            "int f(int x) { return __extension__ (x ?: 42); }",
            "int f(void) { return __extension__ ({ int x=1; x; }); }",
            "int a = {}; static_assert(1); [[maybe_unused]] static int b;",
        ):
            r = tests(code, "-pedantic-errors")
            assert r.returncode == 0 and not r.stderr, r
        compatibility = """static_assert(1);
#if 0b110 != 6
#error wrong binary value
#endif
[[maybe_unused]] static int bin = 0b11;
static void *ptr = nullptr;
int empty = {};
auto deduced = 7;
_BitInt(37) limb;
"""
        flags = ("-pedantic-errors", "-Wc11-c23-compat")
        r = tests(compatibility, *flags)
        assert (
            r.returncode == 0
            and r.stderr.count("warning:") == 8
            and "error:" not in r.stderr
        ), r
        for phrase in (
            "binary constants",
            "attributes before C23",
            "nullptr",
            "empty initializer",
            "type deduction",
            "_BitInt",
            "omitting the string",
        ):
            assert phrase in r.stderr, (phrase, r.stderr)
        # Historical c2x spellings are aliases, including mixed-form ordering.
        alias = tests(compatibility, "-pedantic-errors", "-Wno-c11-c23-compat",
                      "-Wc11-c2x-compat")
        assert alias.returncode == r.returncode and alias.stderr == r.stderr, alias
        iso = tests("""#if __STDC_VERSION__ != 202311L || !defined(__STRICT_ANSI__)
#error expected strict ISO C23 mode
#endif
auto p = nullptr;""", "-std=iso9899:2024")
        assert iso.returncode == 0 and not iso.stderr, iso
        for extra in ("-Wno-c11-c23-compat", "-Wno-c11-c2x-compat", "-w"):
            r = tests(compatibility, *flags, extra)
            assert r.returncode == 0 and not r.stderr, r
        r = tests(compatibility, *flags, "-Werror")
        assert r.returncode != 0 and "error:" in r.stderr, r
        bitint = """#if 5wb != 5 || 7UWB != 7
#error wrong preprocessor value
#endif
unsigned _BitInt(9) x = 7wbu;
__extension__ _BitInt(17) quiet_type;
int quiet_value = __extension__ 21wb;
"""
        for flags, kind in [
            (("-std=c11",), None),
            (("-std=c11", "-pedantic"), "warning"),
            (("-std=c11", "-pedantic-errors"), "error"),
            (("-std=c11", "-pedantic-errors", "-Wno-c11-c2x-compat"), None),
            (("-std=c23", "-pedantic-errors"), None),
            (("-std=c23", "-pedantic-errors", "-Wc11-c23-compat"), "warning"),
        ]:
            result = tests(bitint, *flags)
            assert bool(result.returncode) == (kind == "error"), (flags, result)
            if kind:
                assert result.stderr.count(kind + ":") == 4, (flags, result.stderr)
                assert "'unsigned _BitInt(9)'" in result.stderr, result.stderr
                assert result.stderr.count("literal 'wb' suffixes") == 3, result.stderr
            else:
                assert not result.stderr, (flags, result.stderr)
        # Exercise the same syntax in preprocessor arithmetic and typed C expressions.
        octal = """#if 0O1'10 != 72
#error bad preprocessor value
#endif
static_assert(0o3'77u == 255);
static_assert(_Generic(0O37777777777, unsigned int: 1, default: 0));
"""
        for flags, kind in [
            (("-std=c2y", "-pedantic-errors"), None),
            (("-std=c23",), None),
            (("-std=c23", "-pedantic"), "warning"),
            (("-std=c23", "-pedantic-errors"), "error"),
            (("-std=c23", "-pedantic", "-Werror"), "error"),
            (("-std=c2y", "-Wc23-c2y-compat"), "warning"),
            (("-std=c2y", "-Wc23-c2y-compat", "-Wno-c23-c2y-compat"), None),
        ]:
            r = tests(octal, *flags)
            assert bool(r.returncode) == (kind == "error"), (flags, r)
            if kind:
                assert r.stderr.count(kind + ":") == 3 and "prefixed constants" in r.stderr, r
            else:
                assert not r.stderr, r
        for bad in ("0o", "0Oa", "0O08", "0o1.1", "0O0p0", "0o'1", "0o1''2"):
            assert tests("int n = " + bad + ";", "-std=c2y").returncode, bad
        src.write_text("#if 0o7\n#endif\n")
        for action in ("-E", "-M"):
            r = sp.run([a.cc, "-std=c23", "-pedantic-errors", action, str(src)],
                       capture_output=True, text=True, timeout=10)
            assert r.returncode and "prefixed constants" in r.stderr, (action,r)
    print("pedantic, dialect compatibility and suppression checks passed")


if __name__ == "__main__":
    main()
