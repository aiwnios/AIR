#!/usr/bin/env python3
"""Check C23/GNU auto alignment, typeof declaration alignment, and array declarator constraints."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class C23DeclTypeTests(unittest.TestCase):
    def front(self, src, std="-std=c23", *options):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "case.c"
            path.write_text(src)
            return sp.run([CC, std, "-fsyntax-only", *options, path],
                          capture_output=True, text=True, timeout=5)

    def test_predefined_constants_are_not_declaration_or_label_names(self):
        forms = (
            "int {name};",
            "#define NAME {name}\nint NAME;",
            "int f(void) {{ int {name} = 4; return 0; }}",
            "void {name}(void) {{}}",
            "int (*{name})(int);",
            "typedef int {name};",
            "void f(int {name});",
            "struct S {{ int {name}; }};",
            "struct S {{ unsigned {name}:1; }};",
            "struct {name} {{ int a; }};",
            "union {name} {{ int a; }};",
            "enum {name} {{ enumerator }};",
            "enum E {{ {name} }};",
            "void f(void) {{ {name}: return; }}",
            "void f(void) {{ goto {name}; {name}: return; }}",
        )
        for form in forms:
            for name in ("true", "false", "nullptr"):
                src = form.format(name=name)
                with self.subTest(src=src):
                    legacy = self.front(src, "-std=c17", "-pedantic-errors")
                    self.assertEqual(legacy.returncode, 0, legacy.stderr)
                for std in ("-std=c23", "-std=gnu23", "-std=c2y"):
                    with self.subTest(src=src, std=std):
                        bad = self.front(src, std, "-pedantic-errors")
                        self.assertNotEqual(bad.returncode, 0)
                        self.assertIn(f"'{name}'", bad.stderr)

    def test_predefined_constants_still_allow_preprocessing_and_attributes(self):
        # C23 keywords can be masked while no standard header is included
        # or its macros expanded (7.1.2); expansion happens before parsing.
        src = """
#define SUM(true, false, nullptr) ((true) + (false) + (nullptr))
#define true flag
#define false count
#define nullptr pointer
#if !defined(true) || !defined(false) || !defined(nullptr)
#error expected macro names
#endif
int true = 17, false = 42, nullptr = 9;
#undef true
#undef false
#undef nullptr
#if !true || false || nullptr
#error wrong predefined constant in a condition
#endif
static_assert(SUM(1, 2, 3) == 6);
static_assert(_Generic(true, bool: 1, default: 0));
static_assert(_Generic(false, bool: 1, default: 0));
void *p = nullptr;
int main(void) { return flag != 17 || count != 42 || pointer != 9 || p != nullptr; }
[[custom::true, false::nullptr]] int attribute_names;
"""
        out = self.front(src, "-std=c23", "-pedantic-errors", "-Wno-attributes")
        self.assertEqual(out.returncode, 0, out.stderr)

    def test_typedef_attributes_per_declarator(self):
        ok = self.front("""
typedef int Plain, Low __attribute__((__aligned__(1))), Other;
typedef Plain __attribute__((aligned(16))) High, AlsoHigh;
typedef High Another, LowAgain __attribute__((aligned(2)));
typedef int Wrapped __attribute__((____aligned____(32)));
static_assert(alignof(Plain) == alignof(int) && alignof(Other) == alignof(int));
static_assert(alignof(Low) == 1 && alignof(LowAgain) == 2);
static_assert(alignof(High) == 16 && alignof(AlsoHigh) == 16);
static_assert(alignof(const Another) == 16 && alignof(Wrapped) == alignof(int));
struct __attribute__((__packed__)) S { char c; High h; };
static_assert(__builtin_offsetof(struct S, h) == 1);
int f(Plain *, const High *, void (*)(void));
int f(int *p, const High *q, void (*fn)(void)) { fn(); return *p + *q; }
""", "-std=gnu23", "-Wno-attributes")
        self.assertEqual(ok.returncode, 0, ok.stderr)

    def test_linkage_string_arguments(self):
        ok = self.front(r"""
int value __attribute__((__visibility__("hidden"), section(".items")));
extern int value [[gnu::visibility("hid" "den"), gnu::__section__(".it\145ms")]];
extern int alias __attribute__((alias("val" "ue")));
static_assert(__builtin_has_attribute(value, visibility("hidden")));
static_assert(__builtin_has_attribute(value, section(".items")));
""")
        self.assertEqual(ok.returncode, 0, ok.stderr)
        for arg, diagnostic in (
            ('""', "nonempty string"),
            (r'"hi\0dden"', "embedded NUL"),
            (r'"hidden\t"', "control character"),
            ('"hiddenx"', "unknown ELF visibility"),
            ('"hid" "denx"', "unknown ELF visibility"),
        ):
            with self.subTest(arg=arg):
                bad = self.front(f'int x __attribute__((visibility({arg})));')
                self.assertNotEqual(bad.returncode, 0)
                self.assertIn(diagnostic, bad.stderr)

    def test_auto_with_alignment_specifiers_and_underalign(self):
        ok = self.front("""
alignas(16) auto g1 = 1;
_Alignas(16) const auto g2 = 2;
alignas(0) auto g3 = 3;
constexpr alignas(16) auto g4 = 4;
static_assert(__alignof__(g1) == 16 && alignof(typeof(g1)) == 4);
static_assert(__alignof__(g2) == 16 && _Generic(&g2, const int *: 1, default: 0));
static_assert(__alignof__(g3) == alignof(int));
static_assert(__alignof__(g4) == 16 && alignof(typeof(g4)) == 4 && g4 == 4);
""", "-std=c23", "-pedantic-errors")
        self.assertEqual(ok.returncode, 0, ok.stderr)

        gnu_ok = self.front("""
__attribute__((aligned(16))) __auto_type a1 = 1;
auto a2 __attribute__((aligned(16))) = 2;
static_assert(__alignof__(a1) == 16 && __alignof__(typeof(a1)) == 4);
static_assert(__alignof__(a2) == 16 && __alignof__(typeof(a2)) == 4);
""", "-std=gnu23")
        self.assertEqual(gnu_ok.returncode, 0, gnu_ok.stderr)

        for bad_src in (
            "alignas(2) auto x = 1;\n",
            "alignas(2) int x = 1;\n",
            "struct S { alignas(2) int x; };\n",
            "struct __attribute__((packed)) S { alignas(2) int x; };\n",
        ):
            with self.subTest(bad_src=bad_src):
                bad = self.front(bad_src, "-std=c23")
                self.assertNotEqual(bad.returncode, 0)
                self.assertIn("cannot reduce alignment", bad.stderr)

        bad_ptr = self.front("int x; alignas(16) auto *p = &x;\n", "-std=c23")
        self.assertNotEqual(bad_ptr.returncode, 0)
        self.assertIn("plain identifier declarator", bad_ptr.stderr)

    def test_standard_alignment_is_not_function_alignment(self):
        for src, std in (
            ("alignas(16) int *f(void);", "-std=c23"),
            ("alignas(0) int f(void) { return 1; }", "-std=c23"),
            ("void g(void) { _Alignas(8) extern int f(void); }", "-std=c11"),
            ("typedef int F(void); _Alignas(16) F f;", "-std=gnu17"),
            ("alignas(16) int object, *f(void);", "-std=gnu23"),
        ):
            with self.subTest(src=src):
                bad = self.front(src, std)
                self.assertNotEqual(bad.returncode, 0)
                self.assertIn("alignment for a function", bad.stderr)

        valid = self.front("""
alignas(16) int (*fp)(void);
alignas(16) int *object, array[2];
int f(void) __attribute__((aligned(16)));
static_assert(__alignof__(fp) == 16 && __alignof__(object) == 16);
""", "-std=gnu23")
        self.assertEqual(valid.returncode, 0, valid.stderr)

    def test_typeof_does_not_inherit_object_or_member_alignment(self):
        src = """
__attribute__((aligned(16))) int g0 = 1;
int __attribute__((aligned(16))) g1 = 1;
int g2 __attribute__((aligned(16))) = 1;
alignas(16) int g3 = 1;
typedef int __attribute__((aligned(16))) T1;
T1 g4 = 1;
alignas(32) T1 g5 = 1;
struct S { char c; T1 x; int y __attribute__((packed)); int a[2] __attribute__((aligned(64))); };
static_assert(__alignof__(g0) == 16 && __alignof__(typeof(g0)) == 4);
static_assert(__alignof__(g1) == 16 && __alignof__(typeof(g1)) == 4);
static_assert(__alignof__(g2) == 16 && __alignof__(typeof(g2)) == 4);
static_assert(__alignof__(g3) == 16 && __alignof__(typeof(g3)) == 4);
static_assert(__alignof__(typeof(g4)) == 16 && __alignof__(g5) == 32 && __alignof__(typeof(g5)) == 16);
static_assert(__alignof__(typeof(((struct S *)0)->x)) == 16);
static_assert(__alignof__(typeof(((struct S *)0)->y)) == 4);
static_assert(__alignof__(typeof(((struct S *)0)->a)) == 4);
"""
        p = self.front(src, "-std=gnu23")
        self.assertEqual(p.returncode, 0, p.stderr)

    def test_zero_array_bound_extension_diagnostics(self):
        for std in ("-std=c23", "-std=gnu23"):
            for src in ("void f(int a[static 0]);",
                        "void f(int a[const 3-3]);",
                        "struct S { int head; int tail[0]; };"):
                with self.subTest(std=std, src=src):
                    default = self.front(src, std)
                    self.assertEqual(default.returncode, 0, default.stderr)
                    self.assertNotIn("zero-size", default.stderr)
                    warn = self.front(src, std, "-pedantic")
                    self.assertEqual(warn.returncode, 0, warn.stderr)
                    self.assertIn("warning: ISO C forbids zero-size arrays", warn.stderr)
                    strict = self.front(src, std, "-pedantic-errors")
                    self.assertNotEqual(strict.returncode, 0)
                    self.assertIn("error: ISO C forbids zero-size arrays", strict.stderr)
        valid = self.front("""
void f(int n, int a[static n], int b[static const 2], int c[], int d[*]);
__extension__ void legacy(int a[static 0]);
struct S { int head; __extension__ int tail[0]; };
""", "-std=c23", "-pedantic-errors")
        self.assertEqual(valid.returncode, 0, valid.stderr)
        after = self.front("struct S { __extension__ int a[0]; int b[0]; };",
                           "-std=c23", "-pedantic-errors")
        self.assertNotEqual(after.returncode, 0)
        self.assertEqual(after.stderr.count("ISO C forbids zero-size arrays"), 1, after.stderr)

    def test_member_array_preserves_aggregate_cv(self):
        ok = r"""
struct S { int a[2]; int m[2][2]; int *ptrs[2]; };
const struct S s={0}; volatile struct S v={0}; struct S regular={0};
_Static_assert(_Generic(s.a, const int*:1, default:0), "const array member");
_Static_assert(_Generic(s.m, const int (*)[2]:1, default:0), "const multidimensional member");
_Static_assert(_Generic(s.ptrs, int *const*:1, default:0), "pointer element qualification");
_Static_assert(_Generic(v.a, volatile int*:1, default:0), "volatile array member");
_Static_assert(_Generic(regular.a, int*:1, default:0), "unqualified array member");
int f(void) { int i=0; regular.m[0][i]=3; return s.m[0][i]+v.a[i]; }
"""
        for dialect in ("-std=c17", "-std=c23"):
            with self.subTest(dialect=dialect):
                result = self.front(ok, dialect, "-pedantic-errors")
                self.assertEqual(result.returncode, 0, result.stderr)
        for expression in ("s.a[0]=3;", "s.m[0][1]=3;", "s.ptrs[0]=0;", "int *p=s.a;"):
            with self.subTest(expression=expression):
                result = self.front(ok + "void bad(void) { " + expression + " }",
                                    "-std=c23", "-pedantic-errors")
                self.assertNotEqual(result.returncode, 0, result.stderr)

    def test_aggregate_assignment_with_const_subobjects(self):
        for kind, members in (
            ("struct", "const int x;"),
            ("union", "const int x; int y;"),
            ("struct", "struct { const int x; } nested;"),
            ("struct", "const int x[2][2];"),
            ("struct", "struct { const int x; } nested[2];"),
            ("struct", "const int *const ptr;"),
            ("struct", "const int :0; int x;"),
        ):
            with self.subTest(kind=kind, members=members):
                result = self.front(f"{kind} S {{ {members} }}; void f(void) {{ "
                                    f"{kind} S a={{0}}, b={{0}}; a=b; }}")
                self.assertNotEqual(result.returncode, 0, result.stderr)
                self.assertIn("read-only", result.stderr)
        ok = self.front(r"""
struct S { const int *p; struct { int v; } nest[2]; };
struct T { const int c; int m; };
void f(void) { struct S a={0}, b={0}; a=b;
               struct T t={1,2}; t.m=9; }
""")
        self.assertEqual(ok.returncode, 0, ok.stderr)

    def test_array_declarator_static_and_qualifier_constraints(self):
        valid = self.front("""
void f1(int a[static 3]);
void f2(int a[static const 3]);
void f3(int a[const]);
void f4(int a[const *]);
void f5(int n, int a[static n]);
""", "-std=c23", "-pedantic-errors")
        self.assertEqual(valid.returncode, 0, valid.stderr)

        for bad_src in (
            "void f(int a[static]);\n",
            "void f(int a[static static 3]);\n",
            "int a[static 3];\n",
            "int a[const 3];\n",
            "typedef int A[static 3];\n",
            "int f(void) { return (int)sizeof(int[const 3]); }\n",
            "void f(int a[2][const 3]);\n",
            "void f(int a[2][static 3]);\n",
            "void f(int (*p)[const 3]);\n",
        ):
            with self.subTest(bad_src=bad_src):
                bad = self.front(bad_src, "-std=c23")
                self.assertNotEqual(bad.returncode, 0)
                self.assertIn("error:", bad.stderr)


if __name__ == "__main__":
    unittest.main()
