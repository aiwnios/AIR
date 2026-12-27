#!/usr/bin/env python3
"""Check C23 attribute queries and real diagnostics from the standalone frontend."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")

@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class Attributes(unittest.TestCase):
    def front(self, src, *options):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "attributes.c"
            path.write_text(src)
            return sp.run([CC, "-std=c23", "-fsyntax-only", *options, path],
                          capture_output=True, text=True, timeout=5)

    def test_declarator_attribute_openers(self):
        src = """
int old <:<:deprecated("digraph spelling"):>:>;
struct __attribute((packed)) Packed { char c; int i; };
static_assert(sizeof(struct Packed) == 5);
int ordinary<:2:>;
int read_old(void) { return old + ordinary<:0:>; }
"""
        p = self.front(src)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("digraph spelling", p.stderr)
        self.assertEqual(p.stderr.count("warning:"), 1, p.stderr)

    def test_argless_effect_attributes(self):
        p = self.front("""
int good(void) [[reproducible, unsequenced]];
int empty(void) [[reproducible()]];
int nonempty(void) [[__unsequenced__((1)), unsequenced]];
static_assert(0, "continues after malformed attributes");
""", "-pedantic-errors")
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("'reproducible' attribute does not take any arguments", p.stderr)
        self.assertIn("'unsequenced' attribute does not take any arguments", p.stderr)
        self.assertEqual(p.stderr.count("expected ')' before attribute argument"), 1)
        self.assertIn("continues after malformed attributes", p.stderr)

    def test_packed_query_tracks_declaration_not_layout(self):
        p = self.front("""
#define PACKED __attribute__((packed))
#define H(x) __builtin_has_attribute(x, __packed__)
struct Forward;
typedef const struct Forward CF;
struct Forward { char c; int i; } __attribute__((aligned(8), packed));
CF *ptr;
struct Forward returns_packed(void);
void returns_void(void);
union PACKED U { char c; int i; };
enum PACKED Small { small };
struct Plain { char c; };
#pragma pack(push,1)
struct ByPragma { char c; int i; };
#pragma pack(pop)
struct Fields {
    int a[2] PACKED;
    int b:4 PACKED;
    struct Forward rec;
    int ordinary;
} fields;
static_assert(alignof(struct Forward)==8 && H(struct Forward));
static_assert(H(CF) && H(*ptr) && H(returns_packed()) && !H(returns_packed));
static_assert(!H(ptr) && !H(returns_void()) && !H(struct Forward[1]));
static_assert(H(union U) && H(enum Small));
static_assert(!H(struct Plain) && !H(struct ByPragma));
static_assert(!H(ptr->i) && H(fields.rec));
static_assert(H(fields.a) && !H(fields.a[0]) && H(fields.b) && !H(fields.ordinary));
static_assert(!H(typeof(fields.a)));
""")
        self.assertEqual(p.returncode, 0, p.stderr)
        bad = self.front("static_assert(__builtin_has_attribute(int, packed(1)));")
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("expected 0", bad.stderr)

    def test_feature_query(self):
        p = self.front("""
#define NAME __deprecated__
#if __has_c_attribute(NAME) != 202311L || __has_c_attribute(nodiscard) != 202311L
#error missing declaration diagnostics
#endif
#if __has_c_attribute(maybe_unused) != 202311L
#error missing unused-variable suppression
#endif
#if __has_c_attribute(example::nodiscard) || __has_c_attribute(unsequenced)
#error reported unsupported semantics
#endif
int f(void);
""")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr, "")

    def test_nodiscard_warns_on_discard_and_keeps_redecl(self):
        p = self.front("""
[[nodiscard("status")]] int f(void);
int f(void) { return 7; }
struct [[nodiscard("inspect object")]] Result { int field; };
struct Result take(void);
int g(void) {
    (void)f();
    f();
    take();
    (void)sizeof(f(), 1);
    (void)_Generic(0, int: 1, default: (f(), 2));
    return (f(), f());
}
""")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count("warning: "), 3, p.stderr)
        self.assertEqual(p.stderr.count('nodiscard call: "status"'), 2)
        self.assertIn('nodiscard call: "inspect object"', p.stderr)
        self.assertIn("ignoring return value of type 'struct Result'", p.stderr)
        self.assertEqual(p.stderr.count("note: declared here"), 3, p.stderr)
        p = self.front("[[nodiscard]] void stop(void); void g(void) { stop(); }", "-pedantic-errors")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("void return type", p.stderr)
        self.assertNotIn("ignoring return value", p.stderr)
        p = self.front("[[nodiscard]] int f(void); void g(void) { f(); }", "-w")
        self.assertFalse(p.stderr, p.stderr)
        p = self.front("[[nodiscard]] int f(void); void g(void) { f(); }", "-Werror")
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("error: ignoring return value", p.stderr)

    def test_deprecated_warns_at_use_with_reason(self):
        p = self.front("""
[[deprecated("prefer fresh")]] extern int old(void);
extern int old(void);
typedef int DeprecatedType [[deprecated("replace type")]];
struct Holder { int old_member [[deprecated("replace field")]]; };
enum E { OLD_ENUM [[deprecated("replace enum")]] };
void f(struct Holder *p) {
    DeprecatedType n = old();
    (void)(p->old_member + n + OLD_ENUM);
}
""")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count("warning: "), 4, p.stderr)
        for label in ('"prefer fresh"', '"replace type"', '"replace field"', '"replace enum"'):
            self.assertIn(label, p.stderr)

    def test_gnu_deprecated_reuses_entity_diagnostics(self):
        src = """extern int canonical __attribute__((deprecated("GNU reason")));
extern int shorthand __attribute((__deprecated__));
extern int scoped [[gnu::deprecated("namespace reason")]];
[[deprecated("standard reason")]] extern int standard;
int __attribute__((deprecated("specifier reason"))) middle;
int __attribute__((deprecated())) unused_old;
extern int canonical;
int call(void);
int before(void) { return call(); }
int call(void) __attribute__((deprecated("redeclared function")));
int call(void) { return 7; }
int after(void) {
    return canonical + shorthand + scoped + standard + middle + call();
}
"""
        p = self.front(src, "-pedantic-errors")
        self.assertEqual(p.returncode, 0, p.stderr)
        warnings = p.stderr.splitlines()
        self.assertEqual(len(warnings), 6, p.stderr)
        for name in ("canonical", "shorthand", "scoped", "standard", "middle", "call"):
            self.assertTrue(any(":13:" in w and f"'{name}' is deprecated" in w
                                and "[-Wdeprecated-declarations]" in w
                                for w in warnings), p.stderr)
        for reason in ("GNU reason", "namespace reason", "standard reason",
                       "specifier reason", "redeclared function"):
            self.assertIn(f'"{reason}"', p.stderr)
        self.assertTrue(any("'shorthand' is deprecated [" in w for w in warnings), p.stderr)
        for flags in (("-Werror", "-Wno-deprecated-declarations"), ("-Werror", "-w")):
            quiet = self.front(src, *flags)
            self.assertEqual((quiet.returncode, quiet.stderr), (0, ""))
        error = self.front(src, "-Werror")
        self.assertNotEqual(error.returncode, 0)
        self.assertIn("error: 'canonical' is deprecated", error.stderr)

    def test_deprecated_group_error_override(self):
        src = "__attribute__((deprecated)) int old(void); int f(void) { return old(); }"
        for flags, result, word in (
            (("-Werror=deprecated-declarations",), 1, "error:"),
            (("-Werror", "-Wno-error=deprecated-declarations"), 0, "warning:"),
            (("-Wno-deprecated-declarations", "-Werror=deprecated-declarations"), 1, "error:"),
            (("-Werror=deprecated-declarations", "-Wno-deprecated-declarations"), 0, ""),
        ):
            p = self.front(src, *flags)
            self.assertEqual(bool(p.returncode), bool(result), p.stderr)
            if word: self.assertIn(word, p.stderr)
            else: self.assertEqual(p.stderr, "")

    def test_write_strings_qualifies_only_literals(self):
        src = 'char *p = "text"; char a[] = "text"; int f(void) { a[0]=0; return a[1]; }'
        default = self.front(src, "-Werror")
        self.assertEqual(default.returncode, 0, default.stderr)
        err = self.front(src, "-Wwrite-strings", "-Werror")
        self.assertNotEqual(err.returncode, 0, err.stderr)
        self.assertIn("discards 'const' qualifier", err.stderr)
        disabled = self.front(src, "-Wwrite-strings", "-Wno-write-strings", "-Werror")
        self.assertEqual(disabled.returncode, 0, disabled.stderr)
        good = self.front('const char *p = "x"; char a[]="x"; static_assert(_Generic("x", const char*:1, default:0)); int f(void){a[0]=0; return a[0];}',
                          "-Wwrite-strings", "-Werror")
        self.assertEqual(good.returncode, 0, good.stderr)

    def test_gnu_deprecated_feature_queries(self):
        p = self.front("""
#if !__has_attribute(__deprecated__) || !__has_c_attribute(gnu::deprecated)
#error GNU deprecation implemented but not advertised
#endif
#if __has_c_attribute(other::deprecated)
#error unexpected deprecation from an unrelated namespace
#endif
""")
        self.assertEqual((p.returncode, p.stderr), (0, ""))

    def test_maybe_unused_only_suppresses_marked_objects(self):
        p = self.front("""
void g(void) {
    [[maybe_unused]] int spare = 1;
    int also_spare [[__maybe_unused__]];
    int dead = 2;
    (void)spare;
}
""", "-Wunused-variable")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count("warning: "), 1, p.stderr)
        self.assertIn("unused variable 'dead'", p.stderr)

    def test_warning_options(self):
        p = self.front("""
[[nodiscard, deprecated]] int old(void);
void g(void) { int unused; old(); }
""", "-Werror", "-Wno-deprecated-declarations", "-Wno-unused-result", "-Wno-unused-variable")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr, "")

    def test_nodiscard_declaration_order_and_discard_paths(self):
        p = self.front("""
int query(void);
void before(void) { query(); }
int query [[__nodiscard__("part " "two")]] (void);
void after(int n) {
    (void)query();
    (void)sizeof(query());
    n ? query() : query();
    for (query(); n; query()) break;
    int data[(query(), n)];
    (void)data;
}
""")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count("nodiscard call:"), 5, p.stderr)
        self.assertEqual(p.stderr.count('"part " "two"'), 5, p.stderr)
        self.assertNotIn(":3:", p.stderr)

    def test_nodiscard_metadata_is_specific_to_each_call(self):
        p = self.front("""
struct [[nodiscard("inspect type")]] Result { int value; };
struct Result typed(void);
[[nodiscard("inspect function")]] struct Result specific(void);
int ordinary(void);
void g(void) {
    struct Result (*fp)(void) = typed;
    fp();
    specific();
    ordinary();
    (void)typed();
}
""")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count("warning:"), 2, p.stderr)
        self.assertIn("return value of type 'struct Result'", p.stderr)
        self.assertEqual(p.stderr.count('"inspect type"'), 1, p.stderr)
        self.assertEqual(p.stderr.count('"inspect function"'), 1, p.stderr)
        self.assertEqual(p.stderr.count("declared here"), 1, p.stderr)

    def test_canonical_tag_and_deprecation_spelling(self):
        p = self.front("""
struct [[deprecated("replaced tag")]] Old;
struct Old;
struct Old *ptr;
struct P { int old [[deprecated("replaced designator")]]; };
struct P obj = {.old = 1};
union [[nodiscard("inspect union")]] Result { int value; };
const union Result inspect(void);
struct Plain { int x; };
[[nodiscard("inspect object")]] struct Plain other(void);
void g(void) { inspect(); other(); }
""")
        self.assertEqual(p.returncode, 0, p.stderr)
        for label in ('"replaced tag"', '"replaced designator"', '"inspect union"', '"inspect object"'):
            self.assertEqual(p.stderr.count(label), 1, p.stderr)

    def test_entity_appertainment_and_namespace(self):
        p = self.front("""
void g([[maybe_unused]] int optional, int unused_parameter) {
    int a [[maybe_unused]], unused_variable;
    int foreign [[imaginary::maybe_unused]];
    [[maybe_unused]] spare_label: ;
    unused_label: ;
}
""", "-Wunused-variable", "-Wunused-parameter", "-Wunused-label")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count("warning:"), 5, p.stderr)
        self.assertIn("'imaginary::maybe_unused' scoped attribute directive ignored", p.stderr)
        self.assertIn("unused parameter 'unused_parameter'", p.stderr)
        self.assertIn("unused variable 'unused_variable'", p.stderr)
        self.assertIn("unused variable 'foreign'", p.stderr)
        self.assertIn("unused label 'unused_label'", p.stderr)
        self.assertNotIn("spare_label", p.stderr)

    def test_c23_and_gnu_attribute_modes(self):
        src = "[[nodiscard]] int check(void); void f(void) { check(); }"
        older = self.front(src, "-std=c17")
        self.assertEqual(older.returncode, 0, older.stderr)
        self.assertIn("ignoring return value", older.stderr)
        strict_old = self.front(src, "-std=c17", "-pedantic-errors")
        self.assertEqual(strict_old.returncode, 1, strict_old.stderr)
        self.assertIn("attributes before C23", strict_old.stderr)
        gnu_old = self.front(src, "-std=gnu11")
        self.assertEqual(gnu_old.returncode, 0, gnu_old.stderr)
        self.assertIn("ignoring return value", gnu_old.stderr)
        p = self.front("int present; [[vendor::ignored([})]] int bad;")
        self.assertEqual(p.returncode, 1, p.stderr)
        self.assertIn("unbalanced delimiter", p.stderr)

    def test_nodiscard_appertainment_and_recovery(self):
        src = """
[[nodiscard]];
int [[nodiscard]] type_attr;
void derived(void) [[nodiscard]];
[[nodiscard]] int wrong_entity;
void f(void) { [[nodiscard]] label: ; [[nodiscard]]; goto label; }
"""
        p = self.front(src, "-pedantic-errors")
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(p.stderr.count("attribute ignored"), 4, p.stderr)
        self.assertEqual(p.stderr.count("can only be applied"), 2, p.stderr)
        p = self.front(src)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count("warning:"), 6, p.stderr)
        p = self.front(src, "-pedantic-errors", "-Wno-attributes")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertFalse(p.stderr, p.stderr)

    def test_noreturn_entity_and_arity(self):
        valid = self.front("""
[[noreturn, __noreturn__]] void stop(void);
[[_Noreturn]] void stop(void);
void (*p)(void) = stop;
void ___ignored(void);
[[___Noreturn__]] void end(void);
""", "-pedantic-errors")
        self.assertEqual(valid.returncode, 0, valid.stderr)
        self.assertFalse(valid.stderr, valid.stderr)
        src = """
[[noreturn()]] void stop(void);
[[_Noreturn(1, (2))]] void another(void);
int [[noreturn]] type_attr;
void derived(void) [[noreturn]];
[[__noreturn__]] int object;
void f(void) { [[___Noreturn__]] label: ; [[noreturn]]; goto label; }
"""
        invalid = self.front(src, "-pedantic-errors")
        self.assertNotEqual(invalid.returncode, 0)
        self.assertEqual(invalid.stderr.count("does not take any arguments"), 2, invalid.stderr)
        self.assertEqual(invalid.stderr.count("attribute ignored"), 3, invalid.stderr)
        self.assertEqual(invalid.stderr.count("can only be applied to functions"), 2, invalid.stderr)

    def test_standard_attribute_error_recovery(self):
        src = """
[[deprecated()]] int empty;
[[deprecated("message", 1)]] int excess;
[[nodiscard(("message"))]] int wrapped(void);
[[maybe_unused()]] int no_args_allowed;
int [[deprecated]] old_type;
int [[maybe_unused]] misplaced_type;
void bad(void) { [[deprecated]] label: ; [[maybe_unused]]; goto label; }
static_assert(0, "continues after malformed attributes");
"""
        p = self.front(src, "-pedantic-errors")
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(p.stderr.count("attribute ignored"), 4, p.stderr)
        self.assertIn("parentheses must be omitted", p.stderr)
        self.assertIn("expected ')' after the string literal", p.stderr)
        self.assertIn("expected a string literal", p.stderr)
        self.assertIn("attribute does not take any arguments", p.stderr)
        self.assertIn("continues after malformed attributes", p.stderr)

    def test_attribute_argument_constraints(self):
        for src in ("[[maybe_unused(1)]] int n;",
                    "[[nodiscard(1)]] int f(void);",
                    "[[deprecated()]] int n;",
                    "int n [[nodiscard]];",
                    "struct [[nodiscard]] Forward;",
                    "int f(void) [[nodiscard]];",
                    "void f(void) { [[deprecated]] label: ; }",
                    "typedef int Alias [[nodiscard]];"):
            with self.subTest(src=src):
                p = self.front(src, "-pedantic-errors")
                self.assertNotEqual(p.returncode, 0)
                self.assertIn("error:", p.stderr)

if __name__ == "__main__":
    unittest.main()
