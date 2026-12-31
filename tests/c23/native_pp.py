#!/usr/bin/env python3
"""Exercise AIR's standalone preprocessor without relying on another compiler."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

MACROS = r"""
#define DROP
#define N 42
#define WITH(x,...) x __VA_OPT__(+ x)
#define CAT(x,...) x ## __VA_OPT__(y)
#define STR(x,...) #__VA_OPT__(x)
#define PASTE_RIGHT(x,...) __VA_OPT__(a x ## x) ## b
#define PASTE_LEFT(x,...) a ## __VA_OPT__(x ## x b)
#define AB bad
#define ab wrong
#define bc wrong
#define abc wrong
#define PASTE_BOTH(x,...) a ## __VA_OPT__(x b x) ## c
WITH(5,DROP)
WITH(N,2)
CAT(z)
CAT(z,5)
STR(N,2)
STR(N)
PASTE_RIGHT(,1)
PASTE_LEFT(,1)
PASTE_BOTH(,1)
#define COUNTER(...) __VA_OPT__(__VA_ARGS__) __VA_ARGS__
COUNTER(__COUNTER__)
"""

CONDITIONAL = r"""
#if 0x1'e+1 != 31 || 0x2'E-1 != 45
#error a separator followed by e must not swallow a binary sign
#endif
#define DIGIT_ZERO(x) 17
#define NUM0 DIGIT_ZERO (
#define JOIN_NUM(x) NUM ## x
#if JOIN_NUM(0'\u00c0')) != 17
#error a UCN in a character literal cannot extend the previous pp-number
#endif
#if __STDC_VERSION__ != 202311L
#error wrong language selection
#endif
#if 0
#error inactive
#elifdef __STDC__
#elifndef UNDEFINED
#error second matching branch must not fire
#endif
#if 0
#if 1
#error inactive nested conditional
#elifndef UNKNOWN
#error inactive nested elifndef
#endif
#elifndef UNKNOWN
active
#else
#error wrong branch
#endif
#if true && !false && (1U << 43) == 8796093022208UL && !(0xffffffff > -1)
#error arithmetic must use signed intmax_t for unsuffixed 0xffffffff
#endif
#if !true || false || (1U << 43) != 8796093022208UL
#error wrong preprocessing expression
#endif
#if 1
#line 80 "logical.c"
__LINE__
__FILE__
#endif
#warning test diagnostic payload
"""

EMBED = r"""
#define FILE "with-bytes.bin"
#define COUNT 2
#define END_LIMIT COUNT)
#if __has_embed(FILE limit( END_LIMIT ) != __STDC_EMBED_FOUND__
#error a macro can supply a closing parameter parenthesis
#endif
#if !defined(__has_embed) || __has_embed(FILE limit(COUNT)) != __STDC_EMBED_FOUND__
#error missing resource
#endif
#if __has_embed("empty.bin") != __STDC_EMBED_EMPTY__
#error missing empty resource
#endif
#if __has_embed(FILE limit(0)) != __STDC_EMBED_EMPTY__
#error zero limit must be empty
#endif
#if __has_embed("missing.bin") != __STDC_EMBED_NOT_FOUND__
#error unexpected resource
#endif
#if __has_embed(FILE vendor::unsupported(...))
#error unsupported parameter is not found
#endif
#if !__has_include("first.h") || __has_include("missing.h")
#error header probe
#endif
int f[] = {
#embed FILE limit(COUNT) prefix(9,) suffix(,8)
};
int g[] = {
#embed "empty.bin" prefix(1,) suffix(,2) if_empty(7)
};
int h[] = {
#embed "with-bytes.bin" __limit__(0) if_empty(42)
};
int i[] = {
#embed "with-bytes.bin" gnu::offset(1) limit(1)
};
"""

HEADERS = r"""
#include <stdbool.h>
#include <stdalign.h>
#include <stddef.h>
#include <stdarg.h>
#if defined(bool) || defined(true) || defined(false) || defined(alignof)
#error C23 keywords must not be hidden by macros
#endif
#if __STDC_VERSION_STDDEF_H__ != 202311L || __STDC_VERSION_STDARG_H__ != 202311L
#error missing header version
#endif
static_assert(alignof(max_align_t) == 16);
static_assert(sizeof(nullptr_t) == sizeof(void *));
static_assert(_Generic(true, bool: 1, default: 0));
static_assert(_Generic(nullptr, nullptr_t: 1, default: 0));
int demo(...) { va_list v; va_start(v); int x = va_arg(v, int); va_end(v); return x; }
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, help="aircc or airc23-fe executable")
    a = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-native-pp-") as root:
        p = Path(root)
        (p / "with-bytes.bin").write_bytes(b"\x00\xff\x0a\x80")
        (p / "empty.bin").write_bytes(b"")
        (p / "first.h").write_text("int reachable;\n")
        for d in ("wrapper", "vendor", "nested", "resources"):
            (p / d).mkdir()
        (p / "wrapper" / "same.h").write_text('#include <inner.h>\n#include_next <same.h>\n')
        (p / "nested" / "inner.h").write_text("inner_token\n")
        (p / "vendor" / "same.h").write_text("next_token\n")
        (p / "resources" / "only-here.bin").write_bytes(b"\x80")

        def run(source, *opts, diag=None, compiler=None):
            path = p / "test.c"
            path.write_text(source)
            proc = subprocess.run([compiler or a.cc, "-std=c23", *opts, str(path)],
                                  text=True, capture_output=True, timeout=30)
            if diag:
                assert proc.returncode > 0 and diag in proc.stderr, (proc.args, proc.stderr)
            else:
                assert proc.returncode == 0, (proc.args, proc.stderr)
            return proc

        # A reused argument may carry the enclosing macro's hide set.
        # Keep a recursive name unavailable and expand side effects once.
        nested = """%:define DUP(x) x x
#define WRAP(x) DUP(x)
#define SELF(x) WRAP(SELF(x))
#define PAIR(a, b) WRAP((a, b))
#define REDIRECT WRAP
WRAP(_ordinary)
SELF(7)
PAIR(a, (b,c))
REDIRECT(__COUNTER__)
__COUNTER__
"""
        assert run(nested, "-E", "-P").stdout.split() == [
            "_ordinary", "_ordinary", "SELF(7)", "SELF(7)",
            "(a,", "(b,c))", "(a,", "(b,c))", "0", "0", "1"]
        # Special names with no ordinary macro-table entry still satisfy
        # defined. A longer spelling with the same prefix must not match.
        specials = ("__LINE__ __FILE__ __FILE_NAME__ __COUNTER__ __BASE_FILE__ "
                    "__INCLUDE_LEVEL__ __has_embed __has_include __has_include_next "
                    "__has_c_attribute __has_cpp_attribute __has_attribute "
                    "__has_builtin __has_feature __has_extension __is_identifier")
        for_defined = " && ".join(f"defined({name})" for name in specials.split())
        assert run(f"#if {for_defined} && !defined(__has_feature_extra)\n"
                   "present\n#endif\n", "-E", "-P").stdout.split() == ["present"]
        for directive in ("#if defined(blocked)", "#ifdef blocked", "%:ifndef blocked"):
            run(f"#pragma GCC poison blocked\n{directive}\n#endif\n",
                "-E", "-P", diag="attempt to use poisoned identifier 'blocked'")

        # Paste both arms of the inline boundary (128 includes the NUL).
        # UCN operands must preserve the preprocessing spelling, not
        # borrow pointers into the buffer used to relex the joined token.
        names = ["a" * n + "b" for n in (1, 125, 126, 127, 128, 384)]
        paste = "#define CAT(a,b) a ## b\n#define STR1(x) #x\n#define STR(x) STR1(x)\n"
        source = paste + "".join(f"CAT({name[:-1]},b)\n" for name in names)
        source += r"STR(CAT(raw_,\u00e9))" + "\n" + "CAT(raw_,é)\n"
        got = run(source, "-E", "-P").stdout.split()
        assert got == names + [r'"raw_\u00e9"', "raw_é"], got
        for n in (1, 200):
            word = "a" * n
            run(paste + f"CAT({word},+)\n", "-E", "-P", diag="invalid paste: " + word + "+")

        # A long _Pragma input dies immediately after relex. The name
        # saved by push_macro must still survive until a different pop.
        macro = "x" * 170
        directives = (f"#define {macro} 19\n" + f'_Pragma("push_macro(\\"{macro}\\")")\n'
                      + f"#undef {macro}\n#define {macro} 23\n{macro}\n"
                      + f'_Pragma("pop_macro(\\"{macro}\\")")\n{macro}\n')
        assert run(directives, "-E", "-P").stdout.split() == ["23", "19"]

        # Every candidate here exceeds the inline buffer, including two
        # misses. The winning name must survive nested include_next,
        # dependency emission and subsequent probes.
        deep = p / ("dir" * 45)
        for sub in ("first", "second", "miss"):
            (deep / sub).mkdir(parents=True)
        (deep / "first" / "chain.h").write_text('#include "sibling.h"\n#include_next <chain.h>\n')
        (deep / "first" / "sibling.h").write_text("relative_hit\n")
        (deep / "second" / "chain.h").write_text("next_hit\n")
        (deep / "second" / "data.bin").write_bytes(bytes([9]))
        search = ["-I", str(deep / "miss"), "-I", str(deep / "first"), "-I", str(deep / "second"),
                  "--embed-dir", str(deep / "miss"), "--embed-dir", str(deep / "second")]
        probe = ('#if !__has_include(<chain.h>) || __has_include(<absent.h>) || '
                 '!__has_embed(<data.bin>) || __has_embed(<absent.bin>)\n#error bad probe\n#endif\n'
                 '#include <chain.h>\n#embed <data.bin>\n')
        assert run(probe, "-E", "-P", *search).stdout.split() == ["relative_hit", "next_hit", "9"]
        dep = run(probe, "-M", *search).stdout
        for used in ("first/chain.h", "first/sibling.h", "second/chain.h", "second/data.bin"):
            assert used in dep, dep
        assert "miss/" not in dep, dep

        # Exact short/long owning-string boundary for header spelling.
        sizes = (1, 21, 22, 23, 24, 96)
        for size in sizes:
            header = "h" * size
            (p / header).write_text(f"header{size}\n")
            src = (f"#define HDR <{header}>\n"
                   "#if !__has_include(HDR)\n#error missing\n#endif\n#include HDR\n"
                   f'#include "{header}"\n')
            assert run(src, "-E", "-P", "-I", str(p)).stdout.split() == [f"header{size}"]*2
        # Absolute paths escape the owning local string without referencing
        # its inline bytes. Dependencies and #line must retain the spelling.
        path = p / ("h" * 23)
        output = run(f'#include "{path}"\n', "-M").stdout
        assert str(path) in output, output

        # Default physical locations are already final; after an explicit
        # logical location only the new file/line can appear in the diagnostic.
        remapped = run('#define L __LINE__\nL\n#line 320 "virt.h"\nL\n#error position\n',
                       "-E", "-P", diag="#error position")
        assert "virt.h:321:2:" in remapped.stderr, remapped.stderr
        # Count parentheses in the source-copy pass. A GAS comment starting
        # beyond a 256-node slab boundary still cannot swallow the next line.
        longasm = ".byte " + ",".join(["1"]*160) + " # ((\n.byte 7\n"
        # The public driver translates -x to the direct frontend flag.
        asm_mode = (("--assembler-cpp",) if Path(a.cc).name == "airc23-fe"
                    else ("-x", "assembler-with-cpp"))
        emitted = run(longasm, "-E", "-P", *asm_mode)
        assert emitted.stdout.splitlines()[-1] == ".byte 7", emitted.stdout

        # Diagnose both dangling delimiters, but not one inside an excluded group.
        quotes = run("#if 0\n'\n#endif\n1'2'\n\"\n", "-E",
                     diag="missing terminating ' character")
        assert quotes.stderr.count("missing terminating") == 2, quotes.stderr
        assert ':4:4:' in quotes.stderr and ':5:1:' in quotes.stderr, quotes.stderr
        assert not quotes.stdout, quotes.stdout

        stamp = p / "stamp.c"
        header = p / "stamp.h"
        header.write_text("__TIMESTAMP__\n")
        stamp.write_text('#ifdef __TIMESTAMP__\n__TIMESTAMP__\n#endif\n'
                         '#include "stamp.h"\n#line 40 "virtual.c"\n'
                         '__TIMESTAMP__\n__DATE__ __TIME__\n')
        os.utime(stamp, (12345, 12345))
        os.utime(header, (23456, 23456))
        stamp_env = dict(os.environ, TZ="EST5", SOURCE_DATE_EPOCH="34567")
        stamp_cmd = [a.cc, "-std=c23", "-E", "-P", str(stamp)]
        result = subprocess.run(stamp_cmd, env=stamp_env, check=True,
                                text=True, capture_output=True, timeout=30)
        assert [line.strip() for line in result.stdout.splitlines() if line.strip()] == [
            '"Wed Dec 31 22:25:45 1969"', '"Thu Jan  1 01:30:56 1970"',
            '"Wed Dec 31 22:25:45 1969"', '"Jan  1 1970" "09:36:07"'], result
        invalid = subprocess.run(stamp_cmd, env=dict(stamp_env, SOURCE_DATE_EPOCH="-1"),
                                 text=True, capture_output=True, timeout=30)
        assert invalid.returncode and invalid.stderr.count("SOURCE_DATE_EPOCH") == 1, invalid
        assert 'virtual.c:41:' in invalid.stderr, invalid
        stamp.write_text('#if !defined(__DATE__) || !defined(__TIME__)\n'
                         '#error date and time must be predefined\n#endif\n'
                         '__TIMESTAMP__\n')
        subprocess.run(stamp_cmd, env=dict(stamp_env, SOURCE_DATE_EPOCH="-1"), check=True,
                       text=True, capture_output=True, timeout=30)

        pragmas = r"""
#define DROP_PRAGMA(x)
#define PASS_PRAGMA(x) x
#define IGNORE_INDIRECT(x) DROP_PRAGMA(x)
#define FOR_KIND parallel
int anchor;
PASS_PRAGMA(_Pragma("omp FOR_KIND for"))
IGNORE_INDIRECT(_Pragma("vendor should_not_appear"))
int a; _Pragma("pack(push, 1)") struct Record { char c; int i; };
_Static_assert(sizeof(struct Record) == 5, "pack should survive");
_Pragma("pack(pop)") int tail;
"""
        pp = run(pragmas, "-E", "-P").stdout
        assert "#pragma omp parallel for\n" in pp and "should_not_appear" not in pp, pp
        assert "int a;\n#pragma pack(push, 1)\nstruct Record" in pp, pp
        assert "#pragma pack(pop)\nint tail;" in pp, pp
        run(pragmas, "-fsyntax-only")
        run(pp, "-fsyntax-only")

        integer_widths = (
            "#if __SCHAR_WIDTH__ != __CHAR_BIT__ || __SHRT_WIDTH__ != 16 || "
            "__INT_WIDTH__ != 32 || __LONG_LONG_WIDTH__ != 64\n"
            "#error wrong common target width\n#endif\n"
            "#if __LONG_WIDTH__ != __SIZEOF_LONG__ * __CHAR_BIT__ || "
            "__INT_WIDTH__ != __SIZEOF_INT__ * __CHAR_BIT__\n"
            "#error target width disagrees with ABI size\n#endif\n"
            "#if __LONG_WIDTH__ == 64\nwide_long\n#elif __LONG_WIDTH__ == 32\n"
            "narrow_long\n#else\n#error missing long width\n#endif\n")
        assert run(integer_widths, "-E", "-P").stdout.strip() == "wide_long"
        # CTest calls the frontend directly; the public driver translates its
        # own -m16 and -x flags to this explicitly supported frontend profile.
        driver = Path(a.cc)
        if driver.name == "airc23-fe":
            assert run(integer_widths, "-E", "-P", "--assembler-cpp",
                       "--assembler-i386").stdout.strip() == "narrow_long"
            driver = driver.with_name("aircc")
        assert run(integer_widths, "-E", "-P", "-m16", "-x", "assembler-with-cpp",
                   compiler=str(driver)).stdout.strip() == "narrow_long"

        (p / "wrapper" / "mapped.c").write_text(
            '#include "../first.h"\n#define F __FILE__\nF __BASE_FILE__\n'
            '#line 42 "wrapper/virtual.c"\nF __BASE_FILE__\n')
        for flags, expected in (
            (["wrapper/="], '"mapped.c" "mapped.c" "virtual.c" "mapped.c"'),
            (["wrapper=outer", "wrapper/=inner/"], '"inner/mapped.c" "inner/mapped.c" "inner/virtual.c" "inner/mapped.c"'),
            (["wrapper/=inner/", "wrapper=outer"], '"outer/mapped.c" "outer/mapped.c" "outer/virtual.c" "outer/mapped.c"'),
            (["=p/"], '"p/wrapper/mapped.c" "p/wrapper/mapped.c" "p/wrapper/virtual.c" "p/wrapper/mapped.c"'),
        ):
            proc = subprocess.run([a.cc, "-E", "-P", *("-fmacro-prefix-map=" + f for f in flags),
                                   "wrapper/mapped.c"], cwd=p, check=True, capture_output=True, text=True)
            assert proc.stdout.split() == ("int reachable; " + expected).split(), proc.stdout
        (p / "wrapper" / "diagnostic.c").write_text("#error original path\n")
        proc = subprocess.run([a.cc, "-E", "-fmacro-prefix-map=wrapper/=remapped/",
                               "wrapper/diagnostic.c"], cwd=p, capture_output=True, text=True)
        assert proc.returncode and "wrapper/diagnostic.c" in proc.stderr, proc.stderr
        run("", "-E", "-fmacro-prefix-map=wrapper", diag="expected OLD=NEW")

        dead_comma = "#if 0 ? 1, 2 : 3\nactive\n#endif\n"
        for mode in ("c89", "gnu89"):
            run(dead_comma, "-std=" + mode, "-E", "-pedantic-errors",
                diag="comma operator in operand of #if")
            warning = run(dead_comma, "-std=" + mode, "-E", "-P", "-pedantic")
            assert warning.stdout.strip() == "active" and "comma operator" in warning.stderr, warning
        for mode in ("c99", "gnu99", "c23"):
            allowed = run(dead_comma, "-std=" + mode, "-E", "-P", "-pedantic-errors")
            assert allowed.stdout.strip() == "active" and not allowed.stderr, allowed
        run("#if (0, 1)\nlive\n#endif\n", "-E", "-pedantic-errors",
            diag="evaluated comma operator")

        (p / "repeated-line.h").write_text("int x;\n")
        twice = run('#include "repeated-line.h"\n#include "repeated-line.h"\n', "-E", "-P")
        assert twice.stdout.splitlines() == ["int x;", "int x;"], twice.stdout

        keyword_query = """
#define X int
#if !defined(__is_identifier) || !__is_identifier(X)
#error keyword query must not expand its argument
#endif
__is_identifier(restrict) __is_identifier(inline) __is_identifier(asm)
__is_identifier(bool) __is_identifier(int) __is_identifier(+)
"""
        for mode, expected in {
            "c89": "1 1 1 1 0 0", "gnu89": "1 0 0 1 0 0",
            "c99": "0 0 1 1 0 0", "gnu11": "0 0 0 1 0 0",
            "c23": "0 0 1 0 0 0",
        }.items():
            query = run(keyword_query, f"-std={mode}", "-E", "-P").stdout
            assert query.split() == expected.split(), (mode, query)
        run("__is_identifier(int, char)", "-E", diag="requires exactly one token")
        float_checks = """
#include <float.h>
#if FLT_RADIX != 2 || FLT_MANT_DIG != 24 || LDBL_MANT_DIG != 64
#error wrong target floating-point formats
#endif
#if (defined(DECIMAL_DIG) != (__STDC_VERSION__ >= 199901L))
#error wrong visibility of C99 names
#endif
#if (defined(FLT_TRUE_MIN) != (__STDC_VERSION__ >= 201112L))
#error wrong visibility of C11 names
#endif
#if (defined(INFINITY) != (__STDC_VERSION__ >= 202311L))
#error wrong visibility of C23 names
#endif
#if __STDC_VERSION__ >= 202311L
_Static_assert(_Generic(INFINITY, float: 1, default: 0), "infinity type");
_Static_assert(_Generic(NAN, float: 1, default: 0), "NaN type");
float vars[] = { INFINITY, NAN };
#endif
"""
        headers = Path(__file__).resolve().parents[2] / "c23/frontend/include"
        for mode in ("c89", "c99", "c11", "c23"):
            run(float_checks, f"-std={mode}", "-ffreestanding", "-nostdinc",
                "-isystem", str(headers), "-fsyntax-only")
        comment_src = """/* top */
#define F(x) /* replacement */ x /* after */ + 1
#define S(x) #x
#define N foo // end
#define /* between */ NN bar
F(/* arg */ y)
F /* gap */ (y)
S(a/* arg */b)
N NN
/* before */ #define P hey
P
# /* directive */ define Q why
Q
x // tail
y
F(a // macro line comment
)
#if 0
/* discarded */
#endif
"""
        # GCC -C keeps comments on ordinary lines (including macro argument
        # tokens), but not directive comments or disabled branches.
        expected = """/* top */
/* arg */ y + 1
F /* gap */ (y)
"a/* arg */b"
foo bar
/* before */ #define P hey
P
why
x // tail
y
a /* macro line comment*/ + 1
"""
        assert run(comment_src, "-E", "-P", "-C", "-nostdinc").stdout == expected
        normal = run(comment_src, "-E", "-P", "-nostdinc").stdout
        assert "/*" not in normal and "//" not in normal and "hey" in normal
        run("int x;", "-C", "-fsyntax-only", diag="-C requires -E")
        version_script = """#define JOIN(a,b) a/**/b
VERSION { LINUX_2.6 { global: clock_gettime; }; };
JOIN(LINUX_2,.6)
JOIN(LINUX_,2)
LINUX_2 .6
"""
        version_out = run(version_script, "-E", "-P", "-C", "-nostdinc").stdout
        assert version_out.splitlines() == [
            "VERSION { LINUX_2.6 { global: clock_gettime; }; };",
            "LINUX_2 .6", "LINUX_ 2", "LINUX_2 .6"
        ], version_out
        # The public driver above is also needed for these -c and -x tests.
        # Punctuation emitted by -E is also consumed by non-C tools.
        # Preserve the section name yet never manufacture a C ellipsis
        # when macros expand to three previously separate dot tokens.
        dots = """#define DOT .
#define ID(x) x
.data..percpu
.data. .percpu
ID(DOT)ID(DOT)ID(DOT)ID(DOT)
ID(DOT)ID(DOT).5
ID(DOT)...
"""
        assert run(dots, "-E", "-P", "-nostdinc").stdout.splitlines() == [
            ".data..percpu", ".data. .percpu", ".. ..", ".. .5", ". ...",
        ]
        # The real kernel linker script relies on both spellings: matching
        # input sections and defining a contiguous output section name.
        lds = "SECTIONS { .data..percpu : { *(.data..percpu) } }"
        script = p / "test.lds"
        script.write_text(run(lds, "-E", "-P", "-nostdinc").stdout)
        obj = p / "percpu.o"
        run('__attribute__((section(".data..percpu"))) int counter = 7;', "-c", "-o", str(obj), compiler=str(driver))
        subprocess.run(["ld", "-r", "-T", str(script), str(obj), "-o", str(p / "linked.o")],
                       check=True, capture_output=True)
        dollar_asm = """#define RVA(x) ((x) - entry)
#define KERNEL_ADDRESS(x) ((x)-0xffffffff80000000)
#define IMM 42
sub $RVA(1b), %ebp
subq $KERNEL_ADDRESS(entry), %rbx
mov $IMM, %eax # assembly trailing comment
# Setup stack slot IMM
xor %di, %di # don't loop (
symbol$IMM:
"""
        result = run(dollar_asm, "-E", "-P", "-nostdinc", "-x", "assembler-with-cpp",
                     compiler=str(driver))
        assert result.stdout.splitlines() == [
            "sub $((1b) - entry), %ebp",
            "subq $((entry)-0xffffffff80000000), %rbx",
            "mov $42, %eax # assembly trailing comment",
            "# Setup stack slot 42",
            "xor %di, %di # don't loop (",
            "symbol$42:",
        ], result.stdout
        c_dollar = run("#define A 42\n$A\n", "-E", "-P")
        assert c_dollar.stdout.strip() == "$A", c_dollar.stdout
        # Expanding an unfinished invocation across directives must keep its
        # input alive, even when it spans several temporary storage blocks.
        # A macro from a completed include must also retain its spelling.
        literal = '"' + 'long-spelling-' * 360 + '"'
        (p / "storage.h").write_text("#define KEPT " + literal + "\n")
        for size in (255, 256, 257, 1025):
            words = ["token_" + str(i) for i in range(size)]
            text = ('#include "storage.h"\n#define KEEP(x) x\nKEEP(\n'
                    + ' '.join(words) + '\n#if 1\ntail\n#else\nwrong\n#endif\n)\nKEPT\n')
            assert run(text, "-E", "-P").stdout.split() == [*words, "tail", literal]

        result = run(MACROS, "-E", "-P").stdout
        assert result.split() == ['5', '42', '+', '42', 'z', 'zy', '"42"', '""',
                                  'a', 'b', 'a', 'b', 'a', 'b', 'c', '0', '0'], result
        # Deferred calls alternate as the surrounding argument is rescanned.
        # Direct/indirect self references must remain permanently suppressed.
        deferred = r"""
#define EMPTY()
#define DELAY(f) f EMPTY()
#define FIRST() 1 DELAY(SECOND)()
#define SECOND() 2 DELAY(FIRST)()
#define E(...) __VA_ARGS__
E(E(FIRST()))
#define SELF(x) SELF(x)
E(E(SELF(7)))
#define CYCLE1 CYCLE2
#define CYCLE2 CYCLE1
E(E(CYCLE1))
"""
        result = run(deferred, "-E", "-P").stdout
        assert [line.replace(" ", "") for line in result.splitlines() if line.strip()] == [
            "121SECOND()", "SELF(7)", "CYCLE1"], result
        # A long cycle shares a hide set across sibling tokens. A fresh
        # invocation and an argument prescan must remain independent.
        chain = "".join(f"#define M{i} M{i+1}\n" for i in range(512))
        chain += "#define M512 end M0 M511\n#define ID(a) a\nM0 ID(M0) M0\n"
        assert run(chain, "-E", "-P").stdout.split() == ["end", "M0", "M511"] * 3
        # Keep equal-name cycles distinct across removals/restores, token
        # pasting, unrelated expansions and replacement-list rescans.
        variants = "".join(f"#define A{i} B{i}\n#define B{i} A{i}\n" for i in range(600))
        variants += "#define CAT(a,b) a##b\n#define WRAP(x) x\n"
        variants += " ".join(f"WRAP(CAT(A,{i}))" for i in range(600)) + "\n"
        variants += '#pragma push_macro("A12")\n#undef A12\n#define A12 7\n'
        variants += 'WRAP(B12)\n#pragma pop_macro("A12")\nWRAP(B12) WRAP(A12)\n'
        assert run(variants, "-E", "-P").stdout.split() == [
            *(f"A{i}" for i in range(600)), "7", "B12", "A12"]
        planned = r"""
#define PLAN(x,y,...) y __VA_OPT__(x %:%: y %: x __VA_ARGS__) x
PLAN(a,b,t) PLAN(c,d) PLAN(e,f,u)
"""
        assert run(planned, "-E", "-P").stdout.split() == [
            "b", "ab", '"a"', "t", "a", "d", "c", "f", "ef", '"e"', "u", "e"]
        pack = "#define M(__VA_ARGS__,...) tag, ## __VA_ARGS__\nM(1)\nM(1,2)\n"
        assert run(pack, "-std=gnu23", "-E", "-P").stdout.split() == ["tag", "tag,1"]
        # These names share the low 14 bits of the frontend's name hash.
        # Removing or restoring one cannot change the other's visibility.
        filter_collision = """
#define FILTER_NAME_183 11
#define FILTER_NAME_1250 29
#pragma push_macro("FILTER_NAME_183")
#undef FILTER_NAME_183
#if !defined(FILTER_NAME_1250) || defined(FILTER_NAME_183)
#error removing one macro corrupted another
#endif
FILTER_NAME_1250
#pragma pop_macro("FILTER_NAME_183")
#if !defined(FILTER_NAME_183)
#error restoring a macro lost its definition
#endif
FILTER_NAME_183 FILTER_NAME_1250
#undef FILTER_NAME_1250
FILTER_NAME_183 FILTER_NAME_1250
"""
        assert run(filter_collision, "-E", "-P").stdout.split() == [
            "29", "11", "29", "11", "FILTER_NAME_1250"]
        # Poison tracks source uses and newly pasted names, not old
        # replacement-list spellings, disabled branches or string contents.
        poison = """
#define CAT(a,b) a##b
#define BEFORE blocked
#pragma GCC poison blocked
#if 0
blocked
#endif
BEFORE "blocked"
"""
        assert run(poison, "-E", "-P").stdout.split() == ["blocked", '"blocked"']
        r = run(poison + 'CAT(blo,cked)\nblocked\n_Pragma("GCC poison other") other\n',
                "-E", "-P", diag="attempt to use poisoned identifier 'blocked'")
        assert r.stderr.count("poisoned identifier 'blocked'") == 2, r.stderr
        assert "poisoned identifier 'other'" in r.stderr, r.stderr
        r = run('#if 1 _Pragma("GCC poison never_poisoned")\n'
                'wrong\n#else\nright\n#endif\nnever_poisoned\n',
                "-E", "-P", diag="missing binary operator")
        assert "poisoned identifier" not in r.stderr, r.stderr
        # The driver may discard partial output on preprocessing failure.
        if r.stdout:
            assert r.stdout.split() == ["right", "never_poisoned"], r.stdout
        redefine = "#define TEST a+b\n#define TEST a + b\nTEST\n"
        assert "redefined" in run(redefine, "-std=c23", "-E", "-P").stderr
        run(redefine, "-std=c23", "-pedantic-errors", "-E", diag="redefined")
        reserved = "#define BAD() __VA_OPT__(x)\n#define CAT __VA_ ## ARGS__\nBAD() CAT\n"
        r = run(reserved, "-std=c23", "-E", "-P")
        assert r.stderr.count("requires a variadic macro replacement list") == 2, r.stderr
        assert "".join(r.stdout.split()) == "__VA_OPT__(x)__VA_ARGS__", r.stdout
        run(reserved, "-std=c23", "-pedantic-errors", "-E",
            diag="requires a variadic macro replacement list")
        r = run(CONDITIONAL, "-E", "-P")
        assert r.stdout.split() == ['active', '80', '"logical.c"'], r.stdout
        assert "test diagnostic payload" in r.stderr

        result = run(EMBED, "-E", "-P").stdout
        normalized = re.sub(r"\s+", "", result)
        assert normalized == "intf[]={9,0,255,8};intg[]={7};inth[]={42};inti[]={255};", result
        offset = """
#define START 1
#if __has_embed("with-bytes.bin" clang::offset(START)) != __STDC_EMBED_FOUND__
#error offset inside data not found
#endif
#if __has_embed("with-bytes.bin" __clang__::__offset__(4)) != __STDC_EMBED_EMPTY__
#error offset at EOF not empty
#endif
#embed "with-bytes.bin" clang::offset(START) limit(1)
#embed "with-bytes.bin" clang::offset(5) prefix(10,) suffix(,11) if_empty(71)
"""
        result = run(offset, "-E", "-P")
        assert result.stdout.split() == ["255", "71"], result.stdout
        run('#embed "with-bytes.bin" clang::offset(-1)\n', "-E", diag="invalid embed clang::offset")
        run('#embed "with-bytes.bin" clang::offset(0) gnu::offset(1)\n',
            "-E", diag="duplicate embed parameter")
        run(EMBED, "-fsyntax-only")
        result = run('#include <same.h>\n', "-E", "-I", str(p / "wrapper"),
                     "-I", str(p / "vendor"), "-I", str(p / "nested")).stdout
        assert result.split() == ["inner_token", "next_token"], result
        # Without a search-list origin, include_next behaves like an ordinary
        # include: angle names skip -iquote; quoted names try the file's directory.
        absolute_dir, quote_dir = p / "absolute", p / "quote-only"
        absolute_dir.mkdir()
        quote_dir.mkdir()
        (quote_dir / "fallback.h").write_text("wrong_angle\n")
        (quote_dir / "private.h").write_text("quote_only\n")
        (quote_dir / "local.h").write_text("wrong_local\n")
        (p / "vendor" / "fallback.h").write_text("from_angle\n")
        (p / "local.h").write_text("from_primary_dir\n")
        (absolute_dir / "local.h").write_text("from_absolute_dir\n")
        probe = ('#if __has_include_next(<private.h>)\n'
                 '#error angle probe must skip -iquote\n#endif\n')
        includes = '#include_next <fallback.h>\n#include_next "local.h"\n'
        entry = absolute_dir / "wrapper.h"
        entry.write_text(probe + includes)
        opts = ("-E", "-P", "-iquote", str(quote_dir), "-I", str(p / "vendor"))
        absolute = run(f'#include "{entry}"\n', *opts)
        assert absolute.stdout.split() == ["from_angle", "from_absolute_dir"], absolute
        forced = run("", *opts, "-include", str(entry))
        assert forced.stdout.split() == ["from_angle", "from_absolute_dir"], forced
        primary = run(probe + includes, *opts)
        assert primary.stdout.split() == ["from_angle", "from_primary_dir"], primary
        assert primary.stderr.count("#include_next in primary source file") == 2, primary
        result = run('#embed <only-here.bin>\n', "-E", "--embed-dir", str(p / "resources"))
        assert result.stdout.split() == ["128"], result.stdout
        run("#include MISSING_NAME\n", "-E", diag="after macro expansion")
        run(HEADERS, "-fsyntax-only")
        run('#if __has_embed("with-bytes.bin" gnu::offset(18446744073709551615ULL))\n#endif\n',
            "-E", diag="too large 'gnu::offset' argument")
        old = '#embed "with-bytes.bin" limit(1)\n'
        run(old, "-E", "-std=c17", "-pedantic-errors", diag="'#embed' before C23")
        compat = run(old, "-E", "-std=c17", "-pedantic").stderr
        assert compat.count("'#embed' before C23") == 1, compat
        assert "'#embed' is a C23 feature" in run(old, "-E", "-Wc11-c23-compat").stderr
        exempt = run("(__extension__\n" + old + ")\n", "-E", "-std=c17", "-pedantic-errors")
        assert "'#embed'" not in exempt.stderr, exempt.stderr
        run('#embed "empty.bin" limit(1) limit(2)\n', "-E", diag="duplicate embed")
        run('#embed "empty.bin" limit(-1)\n', "-E", diag="embed limit")
        run('#embed "missing.bin"\n', "-E", diag="cannot open embed resource")
        # Expanding to defined is a GNU-compatible extension, while a
        # directly spelled operator must not trigger the portability warning.
        expansion = ("#define X 1\n#define OP defined\n#define TEST defined X\n"
                     "#define CAT(a,b) a##b\n"
                     "#if defined(X) && OP(X) && TEST && CAT(de,fined) (X)\n"
                     "recognized\n#endif\n")
        for flags, kind in [
            ([], None), (["-Wall"], None), (["-Wextra"], "warning"),
            (["-Wexpansion-to-defined"], "warning"),
            (["-Wpedantic"], "warning"), (["-pedantic-errors"], "error"),
            (["-Werror=expansion-to-defined"], "error"),
            (["-pedantic-errors", "-Wno-expansion-to-defined"], None),
            (["-pedantic-errors", "-Wno-error=expansion-to-defined"], "warning"),
            (["-Wno-expansion-to-defined", "-Wextra"], None),
        ]:
            result = run(expansion, "-E", "-P", *flags,
                         diag="may not be portable" if kind == "error" else None)
            # The driver discards preprocessed output on error; the raw
            # frontend may already have emitted it. Only success promises it.
            if kind != "error":
                assert result.stdout.strip() == "recognized", (flags, result.stdout)
            if kind:
                assert result.stderr.count(f"{kind}:") == 3, (flags, result.stderr)
            else:
                assert not result.stderr, (flags, result.stderr)
        reserved = run("#define defined invalid\n#undef defined\n" + expansion,
                       "-E", "-P", "-std=gnu23", "-Wextra",
                       diag="'defined' cannot be used as a macro name")
        assert reserved.stderr.count("error:") == 2, reserved.stderr
        assert reserved.stderr.count("warning:") == 3, reserved.stderr
        for opt in ("-Ddefined", "-Udefined"):
            run("int empty;\n", "-E", "-std=gnu23", opt,
                diag="'defined' cannot be used as a macro name")
        line_markers = run(
            '#define OP defined O\n# 12 "generated.h" 1 3\n'
            '#if OP\n#endif\n# 9 "source.c" 2\n#if OP\n#endif\n',
            "-E", "-Wexpansion-to-defined")
        assert line_markers.stderr.count("warning:") == 1, line_markers.stderr
        assert "source.c:9:" in line_markers.stderr, line_markers.stderr

        sysdir = p / "syshdr"
        sysdir.mkdir()
        (sysdir / "system-probe.h").write_text("#define OP defined O\n#if OP\n#endif\n")
        syslib = run("#include <system-probe.h>\n#if OP\n#endif\n",
                     "-E", "-Wexpansion-to-defined", "-isystem", str(sysdir))
        assert syslib.stderr.count("warning:") == 1, syslib.stderr
        assert "test.c:2:" in syslib.stderr, syslib.stderr

        # Failure in one conditional must neither activate a branch nor
        # prevent diagnostics from later independent conditionals.
        bad_queries = run(
            "#define QUERY __has_c_attribute\n"
            "#if QUERY 0\n#error bad branch\n#endif\n"
            "#if QUERY (0\n#error bad branch\n#endif\n"
            "#if QUERY (abc\n#error bad branch\n#endif\n"
            "#if QUERY (vendor::0) || 1\n#error bad branch\n#endif\n"
            "#if QUERY (gnu::unused)\n#elif QUERY (broken::)\n#error inactive\n#endif\n"
            "#if !QUERY(nodiscard)\n#error valid query failed after recovery\n#endif\n",
            "-E", diag="missing '('")
        assert bad_queries.stderr.count("error:") == 4, bad_queries.stderr
        for line, msg in [(2, "missing '('"), (5, "requires an identifier"),
                          (8, "missing ')'"), (11, "identifier required after scope")]:
            assert any(f":{line}:" in d and msg in d for d in bad_queries.stderr.splitlines()), bad_queries.stderr

        # Recognizing an attribute's spelling is not implementing it.
        noreturn_probe = run(
            "#if __has_c_attribute(noreturn) || __has_attribute(noreturn)\n"
            "#error noreturn capability was advertised prematurely\n"
            "#endif\n#if !__has_c_attribute(nodiscard)\n"
            "#error supported nodiscard capability was lost\n#endif\nyes\n", "-E", "-P")
        assert noreturn_probe.stdout.strip() == "yes", noreturn_probe.stdout
        run("[[noreturn(42)]] void bad(void);\n", "-fsyntax-only",
            diag="attribute does not take any arguments")
        run("[[noreturn]] int bad;\n", "-pedantic-errors", "-fsyntax-only",
            diag="can only be applied to functions")
        run('#define BAD(x, ...) __VA_OPT__(__VA_OPT__(x))\n', "-E", diag="cannot be nested")
        run('#define BAD(x, ...) x __VA_OPT__(##) __VA_ARGS__\n', "-E",
            diag="cannot appear at start of __VA_OPT__ argument")
        run('#define BAD(x, ...) x __VA_OPT__(x %:%:) __VA_ARGS__\n', "-E",
            diag="cannot appear at end of __VA_OPT__ argument")
        run('#if !defined(MISSING) || MISSING\n#endif\n'
            '#if 0 && MISSING\n#endif\n'
            '#if true ? false : MISSING\n#endif\n', "-E", "-Wundef", "-Werror")
        run('#if 0 ? DEAD : LIVE\n#endif\n', "-E", "-Wundef", "-Werror",
            diag="'LIVE' is not defined")
        run('#if 1\n#else\n#elifdef X\n#endif\n', "-E", diag="'#elifdef' after '#else'")
        broken_groups = run(
            "#elifdef STRAY\n"
            "#if 0\n#else\n#elifndef BAD\n#error invalid branch ran\n#endif\n"
            "#if 0\n#elifdef\n#error invalid branch ran\n#endif\n"
            "#if 0\n#elifndef ,\n#error invalid branch ran\n#endif\n"
            "#if 1\n#elifdef ,\n#error skipped operand was parsed\n#endif\n",
            "-E", diag="without '#if'")
        assert broken_groups.stderr.count("error:") == 5, broken_groups.stderr
        assert "the conditional began here" in broken_groups.stderr, broken_groups.stderr
        assert "no macro name given" in broken_groups.stderr, broken_groups.stderr
        assert "macro names must be identifiers" in broken_groups.stderr, broken_groups.stderr
        run('#warning promoted\n', "-E", "-Werror", diag="promoted")
        print("PASS: native C23 macro expansion, conditionals, resources, headers, diagnostics")


if __name__ == "__main__":
    main()
