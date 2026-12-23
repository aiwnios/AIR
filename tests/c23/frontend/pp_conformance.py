#!/usr/bin/env python3
"""C23 phase-1–4 fixtures. Only the original lexer + preprocessor run tested input."""
import argparse
from pathlib import Path
import os
import shlex
import subprocess as sp
import tempfile

ROOT = Path(__file__).resolve().parents[3]
SRC = ROOT / "c23/frontend"
HERE = Path(__file__).resolve().parent

# (N3220 clause, source, space-delimited plain expected tokens), or expected error.
# "oracles" means comparable by token stream with the listed same-target compiler(s).
CASES = {
    "macro-splice-comment-digraph": ("5.1.1.2/6.4.6/6.10.5",
        r'''%:define NA\
ME(a,b) a %:%: b
%:define Q(x) %:x
NAME(re,scan) Q( one/**/two %: "c\\d" )
''', ['rescan', r'"one two %: \"c\\\\d\""'], "both"),
    "longest-punctuator-prefixes": ("6.4/6.4.6",
        "prefix %:%: %:% %: ## # <::> <=<<= >=>>= >>== ... .. . :: :> <% %> &&= ||| ->--\n",
        ["prefix", "%:%:", "%:", "%", "%:", "##", "#", "<:", ":>",
         "<=", "<<=", ">=", ">>=", ">>=", "=", "...", ".", ".", ".",
         "::", ":>", "<%", "%>", "&&", "=", "||", "|", "->", "--"], ""),
    "ucn-name-original-spelling": ("6.4.2.1/6.10.5.3",
        r'''#define \u03c0 81
#define RAW(x) #x
#define GLUE(a,b) a ## b
π \u03C0 GLUE(\u03c0,_end) RAW( \u03C0 π )
''', ["81", "81", r"\u03c0_end", r'"\u03C0 π"'], ""),
    "phase1-bom-crlf-phase2-splicing": ("5.1.1.2",
        "\ufeff#define LO\\\r\nNG yes\r\nLONG\r\n__LINE__\r\n", ["yes", "4"], "both"),
    "phase1-nfc-reject": ("6.4.2.1",
        "#define e\u0301 1\n", "normalization form NFC", ""),
    "phase3-no-c23-trigraph-substitution": ("5.1.1.2/6.4",
        "??=define ONE 1\nONE\n", "? ? = define ONE 1 ONE".split(), "both"),
    "macro-empty-preserves-spacing": ("6.10.5.2/6.10.5.3",
        "#define RAW(x) #x\n#define TWICE(x) RAW(x)\n#define EMPTY\nTWICE(a EMPTY+b)\n",
        ['"a +b"'], "both"),
    "macro-ucn-parameter-different-spelling": ("6.10.5",
        r"""#define SAME(\u03c0) \u03c0
#define SAME(π) \u03c0
""", ["--warning--", "SAME redefined"], ""),
    "macro-reserved-query": ("6.10.10.1",
        "#define __has_include(x) 1\n", "predefined name", ""),
    "macro-reserved-undef": ("6.10.10.1",
        "#undef __STDC_HOSTED__\n", "predefined name", ""),
    "macro-reserved-va-opt": ("6.10.5",
        "#define not_variadic(x) __VA_OPT__(x)\n", ["--warning--", "variadic macro"], ""),
    "c23-predefined-macros": ("6.10.10.2",
        """#if __STDC__ == 1 && __STDC_VERSION__ == 202311L && __STDC_UTF_16__ == 1 && __STDC_UTF_32__ == 1 && !defined(__cplusplus)
conforming_macro_values
#endif
""", ["conforming_macro_values"], "both"),
    "x86-64-elf-glibc-redirect-label-prefix": ("GNU ELF predefines",
        """#define C_I(a,b) a ## b
#define C(a,b) C_I(a,b)
#define S_I(a) #a
#define S(a) S_I(a)
S(C(__USER_LABEL_PREFIX__, __isoc23_strtoul))
""", ['"__isoc23_strtoul"'], "both"),
    "nested-rescan-and-arg-prescan": ("6.10.5.2/6.10.5.5",
        '''#define f(x) 2*x
#define g f
#define ID(x) x
#define h(x) ID(x)
#define self(x) self(x)
g(g(3)) h(f)(4) self(self(5))
''', "2 * 2 * 3 2 * 4 self ( self ( 5 ) )".split(), "both"),
    "vaopt-expanded-empty-and-paste": ("6.10.5.2/6.10.5.4",
        '''#define NOTHING
#define V(x,...) x __VA_OPT__(, __VA_ARGS__)
#define CAT(x,...) x ## __VA_OPT__(__VA_ARGS__)
V(z) V(y,NOTHING) V(x,a,b) CAT(q) CAT(r,s)
''', "z y x , a , b q rs".split(), "both"),
    "elifdef-true-short-circuit": ("6.10.2",
        '''#define YES
#if (true == false) || (false && (1/0))
#error wrong
#elifndef YES
#error wrong
#elifdef YES
correct
#elif broken ~~ string
#error wrong
#endif
''', ["correct"], "both"),
    "intmax-and-signedness": ("6.4.4.2/6.10.2",
        """#if 0xffffffff > 0 && -1 < 0xffffffff && -1 > 0xffffffffffffffffU && 0
#error wrong
#endif
#if 0xffffffffffffffff == 18'446'744'073'709'551'615ULL && (1?-1:0U) > 0 && -1WB < 0 && -1UWB > 0 && ((-2 >> 1U) < 0)
valid
#endif
""", ["valid"], "both"),
    "int-bad-suffix": ("6.4.4.2/6.10.2", "#if 1Wb\n#endif\n", "integer", "both"),
    "int-invalid-separator": ("6.4.4.2/6.10.2", "#if 0x'123\n#endif\n", "integer", "both"),
    "int-width-overflow": ("6.4.4.2/6.10.2", "#if 18446744073709551616U\n#endif\n", "integer", "both"),
    "int-unsupported-signed-decimal": ("6.4.4.2/6.10.2", "#if 9223372036854775808\n#endif\n", "integer", "both"),
    "int-signed-overflow": ("6.6/6.10.2", "#if 9223372036854775807 + 1\n#endif\n", "overflow", "gcc"),
    "int-shift-count": ("6.5.8/6.10.2", "#if 1 << 64\n#endif\n", "shift", "gcc"),
    "int-unevaluated-subexpressions": ("6.6/6.10.2",
        """#if (0 && ((1/0) + (1<<90) + (9223372036854775807 + 1))) || (1 ? 1 : (0, 3))
ok
#endif
""", ["ok"], "both"),
    "char-ucn-and-width": ("6.4.4.5/6.10.2",
        r'''#if u'\u00e9' == 233 && u'é' == 233 && U'\U0001f34c' == 0x1f34c && u8'\xff' == 255 && '\xff' == -1 && -1 < L'a'
correct
#endif
''', ["correct"], "both"),
    "char-prefixed-multichar": ("6.4.4.5/6.10.2", "#if u'ab'\n#endif\n", "character", "clang"),
    "char-unknown-escape": ("6.4.4.5/6.10.2", "#if '\\c'\n#endif\n", "escape", "both"),
    "char-escape-range": ("6.4.4.5/6.10.2", "#if '\\x100'\n#endif\n", "escape", "both"),
    "char-short-ucn": ("6.4.3/6.10.2", "#if U'\\u123'\n#endif\n", "universal", "both"),
    "line-replace-and-decode": ("6.10.6",
        r'''#define NUM 1'234
#define NAME "ab\" cd\\x"
#line NUM NAME
__FILE__ __LINE__
''', [r'"ab\" cd\\x"', "1234"], "both"),
    "line-zero": ("6.10.6", "#line 0\n", "#line", "gcc"),
    "line-extra": ("6.10.6", '#line 42 "file.c" extra\n', "#line", "both"),
    "line-wide-filename": ("6.10.6", '#line 42 u8"file.c"\n', "#line", "both"),
    "endif-extra": ("6.10.2", '#if 1\n#endif ignored\n', "#endif", "both"),
    "else-extra": ("6.10.2", '#if 0\n#else ignored\n#endif\n', "#else", "both"),
    "conditional-header-is-opaque": ("6.4.7/6.10.2/6.10.3",
        '''#define BASE no_match
#if __has_include(<BASE.h>) && __has_include("BASE.h")
#include <BASE.h>
#endif
''', ["literal_header"], "both"),
    "conditional-header-with-space-and-parens": ("6.4.7/6.10.2/6.10.3",
        '''#if __has_include(<file space).h>)
#include <file space).h>
#endif
''', ["complex_header"], "both"),
    "conditional-header-probe-invalid": ("6.10.2", "#if __has_include(123)\n#endif\n", "header", "both"),
    "warning-is-diagnostic-not-macro-expansion": ("6.10.7",
        "#define A hidden\n#warning A\nokay\n", ["okay"], "both"),
    "attr-no-false-capability": ("6.10.2/6.7.13",
        "#if __has_c_attribute(reproducible) || __has_c_attribute(noreturn) || __has_c_attribute(unsequenced)\n#error unsupported attribute reported\n#endif\nyes\n",
        ["yes"], ""),
    "attr-not-an-attribute-token": ("6.10.2", "#if __has_c_attribute(42)\n#endif\n", "attribute", "both"),
    "embed-limits": ("6.10.4",
        '''#define COUNT 1U + 1
#if __has_embed("data.bin" limit(0)) == __STDC_EMBED_EMPTY__ && __has_embed("empty.bin") == __STDC_EMBED_EMPTY__ && __has_embed("data.bin" limit(9)) == __STDC_EMBED_FOUND__
#embed "data.bin" __limit__(COUNT) prefix(pre,) suffix(,post)
#embed "data.bin" limit(0) prefix(not_here) suffix(not_here) if_empty(empty_marker)
#endif
''', "pre , 0 , 255 , post empty_marker".split(), "gcc"),
    "embed-computed-balanced-and-outer-defined": ("6.10.2/6.10.4",
        """#define NAME "data.bin"
#define END 2)
#define ENABLE 1
#if __has_embed(NAME limit(END) == __STDC_EMBED_FOUND__ && defined(ENABLE)
ok
#endif
""", ["ok"], "gcc"),
    "embed-computed-argument-open-delimiter": ("6.10.2/6.10.4",
        """#define FILE "data.bin"
#define OPEN limit(
#if __has_embed(FILE OPEN 1)) == __STDC_EMBED_FOUND__
computed
#endif
#if __has_embed("data.bin" OPEN 1)) == __STDC_EMBED_FOUND__
literal
#endif
""", ["computed", "literal"], "both"),
    "embed-availability-in-limit-constant": ("6.10.2/6.10.4.2",
        """#embed "data.bin" limit(__has_embed("data.bin") == __STDC_EMBED_FOUND__)
#embed "data.bin" limit(__has_include("BASE.h"))
""", ["0", "0"], "both"),
    "embed-oversized-limit-clamps": ("6.10.4.2",
        '#embed "data.bin" limit(18446744073709551615U)\n',
        "0 , 255 , 41".split(), "both"),
    "embed-probe-missing-limit-zero": ("6.10.2/6.10.4.2",
        '#if __has_embed("missing.bin" limit(0)) == __STDC_EMBED_NOT_FOUND__\nok\n#endif\n',
        ["ok"], "both"),
    "embed-unknown-prefix": ("6.10.1/6.10.2",
        '''#if __has_embed("data.bin" alien::unknown([{}])) == __STDC_EMBED_NOT_FOUND__
valid
#endif
''', ["valid"], "both"),
    "embed-unknown-unprefixed": ("6.10.1/6.10.2",
        '#if __has_embed("data.bin" unknown(2))\n#endif\n', "embed", ""),
    "embed-unbalanced-nonparen": ("6.10.1/6.10.4",
        '#embed "data.bin" prefix([)]\n', "embed", ""),
    "embed-defined-direct": ("6.10.4.2",
        '#define SIZE 1\n#embed "data.bin" limit(defined(SIZE))\n', "defined", "both"),
    "embed-defined-query": ("6.10.4.2",
        '#define SIZE 1\n#if __has_embed("data.bin" limit(defined(SIZE)))\n#endif\n', "defined", "both"),
    "embed-defined-macro": ("6.10.4.2",
        '#define D(x) defined(x)\n#define SIZE 1\n#if __has_embed("data.bin" limit(D(SIZE)))\n#endif\n', "defined", "both"),
}

# The #if evaluator is recursive descent: pathological nesting must produce a
# diagnostic instead of exhausting the C stack. 40k levels overflowed the
# stack before the depth guard, in both release and sanitizer builds.
CASES["deep-if-expression-nesting"] = (
    "6.10.1",
    "#if " + "(" * 40000 + "1" + ")" * 40000 + "\n#endif\n",
    "expression nesting exceeds implementation limit", "")

# GNU extensions have a dialect-sensitive result and are normally compared
# without -pedantic-errors (Clang also diagnoses the comma extension then).
GNU_PACK_SOURCE = r"""
#define STR_RAW(...) #__VA_ARGS__
#define STR(x) STR_RAW(x)
#define VALUE 42
#define EMPTY
#define PLAIN(x,...) {x, ## __VA_ARGS__}
#define CHAIN(x,...) {x ## , ## __VA_ARGS__}
#define NAMED(x,rest...) {x %:%: , %:%: rest}
#define ONLY(...) {, ## __VA_ARGS__}
#define NAMED_ONLY(__VA_ARGS__...) {, ## __VA_ARGS__}
STR(PLAIN(1))
STR(PLAIN(1,))
STR(PLAIN(1,EMPTY))
STR(PLAIN(1,VALUE))
STR(PLAIN(1, VALUE))
STR(CHAIN(VALUE))
STR(CHAIN(,VALUE))
STR(NAMED(VALUE))
STR(NAMED(, VALUE))
STR(ONLY())
STR(ONLY(EMPTY))
STR(NAMED_ONLY())
STR(PLAIN(1,PLAIN(2)))
"""
PACK_PREFIX = ['"{1}"', '"{1,}"', '"{1,}"', '"{1,42}"', '"{1, 42}"',
               '"{42}"', '"{,42}"', '"{42}"', '"{, 42}"']
PACK_SUFFIX = ['"{1,PLAIN(2)}"']
GNU_CASES = {
    # (source, expected tokens or error, command-line options)
    "gnu-pack-gnu23": (GNU_PACK_SOURCE,
        PACK_PREFIX + ['"{}"', '"{,}"', '"{}"'] + PACK_SUFFIX, ["-std=gnu23"]),
    "gnu-pack-c23": (GNU_PACK_SOURCE,
        PACK_PREFIX + ['"{,}"', '"{,}"', '"{,}"'] + PACK_SUFFIX, ["-std=c23"]),
    "gnu-pack-chain-explicit-empty": ("#define X(x,...) x##,##__VA_ARGS__\nX(1,)\n",
        "invalid paste: 1,", ["-std=gnu23"]),
    "gnu-pack-chain-present": ("#define X(x,...) x##,##__VA_ARGS__\nX(1,2)\n",
        "invalid paste: 1,", ["-std=gnu23"]),
    "gnu-pack-right-paste": ("#define X(x,...) x,##__VA_ARGS__##end\nX(1)\n",
        "invalid paste: ,end", ["-std=gnu23"]),
    "gnu-pack-pedantic": ("#define X(args...) args\nX(42)\n",
        "named variadic macros are a GNU extension", ["-std=c23", "-pedantic-errors"]),
}

def compile_probe(path):
    sp.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O2",
            "-I", str(SRC), *(str(SRC / (n+".c")) for n in ("common", "lex", "pp")),
            str(HERE / "pp_probe.c"), "-o", str(path)], check=True)

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe", type=Path)
    p.add_argument("--gcc", type=Path)
    p.add_argument("--clang", type=Path)
    p.add_argument("--match", default="")
    args = p.parse_args()
    fails, passed, diff = 0, 0, 0
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        probe = args.probe.resolve() if args.probe else tmp / "probe"
        if not args.probe:
            compile_probe(probe)
        for name, content in {"data.bin": bytes((0,255,41)), "empty.bin": b"",
                "BASE.h": b"literal_header\n", "file space).h": b"complex_header\n"}.items():
            (tmp / name).write_bytes(content)
        all_cases = CASES | {name: ("GNU variadic macros", src, expected, "both")
                             for name, (src, expected, _) in GNU_CASES.items()}
        for name, (clause, source, expected, oracles) in all_cases.items():
            if args.match not in name:
                continue
            inp = tmp / (name + ".c")
            inp.write_text(source)
            gnu_case = GNU_CASES.get(name)
            mode = [*(gnu_case[2] if gnu_case else ["-std=c23"]), "-I", tmp]
            native = sp.run([probe, "--tokens", *mode, inp], check=False, capture_output=True, text=True)
            out = native.stdout.splitlines()
            diag = native.stderr
            if name == "ucn-name-original-spelling" and not native.returncode:
                native = sp.run([probe, *mode, inp], check=False, capture_output=True, text=True)
                # Raw spelling for the emitted pasted identifier, ignoring intertoken spaces.
                out = native.stdout.strip().split(maxsplit=3)
                diag = native.stderr
            ok = (native.returncode == 0 and out == expected) if isinstance(expected, list) else (
                native.returncode == 1 and expected in diag)
            if isinstance(expected, list) and expected[:1] == ["--warning--"]:
                ok = native.returncode == 0 and not out and expected[1] in diag
            if name.startswith("warning-"):
                ok &= "#warning A" in diag and "hidden" not in diag
            if ok:
                passed += 1
            else:
                print(f"FAIL native {name} [{clause}] expected {expected!r}, got {out!r} ({native.returncode}): {diag.strip()}")
                fails += 1
            for compiler, selection in ((args.gcc,"gcc"),(args.clang,"clang")):
                if not compiler or oracles not in (selection, "both"):
                    continue
                flags = [] if gnu_case else ["-pedantic-errors", "-Wno-error=cpp"]
                actual = sp.run([compiler.resolve(), *flags, *mode, "-E", "-P", inp],
                    check=False, capture_output=True, text=True)
                if isinstance(expected, list) and actual.returncode == 0:
                    i = tmp / "ref-output.i"
                    i.write_text(actual.stdout)
                    tt = sp.run([probe, "--read-tokens", i], check=False, capture_output=True, text=True)
                    same = tt.returncode == 0 and tt.stdout.splitlines() == expected
                else:
                    same = (not isinstance(expected, list) and actual.returncode != 0
                            and inp.name in actual.stderr)
                if same:
                    diff += 1
                else:
                    print(f"FAIL {selection} oracle {name}: ({actual.returncode}) {actual.stdout!r} {actual.stderr.strip()}")
                    fails += 1
    print(f"{passed} native clauses exercised, {diff} oracle comparisons matched, {fails} failures")
    return int(bool(fails))

if __name__ == "__main__":
    raise SystemExit(main())
