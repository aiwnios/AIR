#!/usr/bin/env python3
"""Exercise the native frontend lexer; no host compiler evaluates these inputs."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

FRONT = os.environ.get("AIR_C23_FRONTEND")

@unittest.skipUnless(FRONT, "set AIR_C23_FRONTEND to the native frontend executable")
class LexicalTests(unittest.TestCase):
    def front(self, src, *options):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)/"input.c"
            path.write_bytes(src if isinstance(src, bytes) else src.encode("utf-8"))
            return sp.run([FRONT, *options, str(path)], capture_output=True, timeout=5)

    def test_boolean_keyword_recovery(self):
        src = ("typedef int bool;\nint bool;\n"
               "typedef enum { true=1, false=0 } _Bool;\n"
               "static_assert(0, \"parsing continued\");\n")
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0)
        for error in (b"'bool' cannot be defined via 'typedef'",
                      b"'bool' cannot be used here",
                      b"cannot use keyword 'true' as enumeration constant",
                      b"parsing continued"):
            self.assertIn(error, p.stderr)
        old = self.front("typedef int bool; enum { false, true }; bool x=true;",
                         "-std=c17", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(old.returncode, 0, old.stderr)

    def test_fixed_enum_forward_scope(self):
        good = """
enum shade { black };
enum ready : unsigned char;
void f(void) {
    enum shade;
    static_assert(sizeof(enum shade) == sizeof(int));
    enum shade : short;
    static_assert(sizeof(enum shade) == sizeof(short));
    enum ready;
    static_assert(sizeof(enum ready) == 1);
}
enum ready;
enum ready : unsigned char { waiting };
"""
        p = self.front(good, "-std=gnu23", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        for declaration in ("enum e;", "enum e *p;"):
            with self.subTest(declaration=declaration):
                bad = f"{declaration} enum e : int;\nstatic_assert(0, \"recovered\");"
                p = self.front(bad, "-std=gnu23", "-fsyntax-only")
                self.assertNotEqual(p.returncode, 0, p.stderr)
                self.assertIn(b"declared both with and without fixed underlying type", p.stderr)
                self.assertIn(b"recovered", p.stderr)

    def test_enum_compatibility_during_definition(self):
        declarations = """
enum shade { gray = 1 } original;
void f(void) {
    enum shade;
    static_assert(_Generic(&original, enum shade *: 1, default: 0));
    enum shade {
        gray = _Generic(&original, enum shade *: 2, default: 1),
        white = _Generic((enum shade *)0, enum shade *: 2, default: 3)
    };
    static_assert(gray == 1 && white == 2);
    static_assert(_Generic(&original, enum shade *: 0, default: 1));
}
void g(void) {
    enum shade { gray = _Generic(&original, enum shade *: 2, default: 1) };
    static_assert(gray == 1);
    static_assert(_Generic(&original, enum shade *: 1, default: 0));
}
enum shade { gray = _Generic(&original, enum shade *: 1, default: 0) };
"""
        for mode in ("c23", "gnu23"):
            with self.subTest(mode=mode):
                p = self.front(declarations, f"-std={mode}", "-fsyntax-only")
                self.assertEqual(p.returncode, 0, p.stderr)

    def test_enum_colon_context(self):
        src = """
typedef unsigned short storage;
enum wide : storage { hi = 300 };
enum narrow { bit_count = 1u };
struct fields { enum narrow : bit_count; enum wide : 2; enum wide x : 9; };
static_assert(sizeof(enum wide) == sizeof(storage));
static_assert(_Generic(hi, enum wide: 1, default: 0));
int f(void) { return _Generic(hi, enum wide: (int){1}, default: 0); }
static_assert(sizeof(enum : unsigned char { zero }) == 1);
"""
        for mode in ("c23", "gnu23"):
            with self.subTest(mode=mode):
                p = self.front(src, f"-std={mode}", "-fsyntax-only")
                self.assertEqual(p.returncode, 0, p.stderr)

    def test_enum_redeclaration_ranges(self):
        src = """
enum a { first = 1 };
enum a { first = (unsigned long long)__INT_MAX__ + 1U };
enum b : signed char { second = 1 };
enum b : signed char { second = 128 };
enum c { third = 0, last = __INT_MAX__ * 2U + 1U };
enum c { last = __INT_MAX__ * 2U + 1U, third };
enum d : unsigned char { fourth = 0, high = 255 };
enum d : unsigned char { high = 255, fourth };
static_assert(first == 1 && second == 1 && third == 0 && fourth == 0);
static_assert(_Generic(first, int: 1));
static_assert(sizeof(enum b) == 1 && sizeof(enum c) == sizeof(int));
static_assert(0, "continued after four invalid enumerators");
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 5, p.stderr)
        self.assertEqual(p.stderr.count(b"redeclared enumerator outside the range"), 2, p.stderr)
        for error in (b"outside the range of underlying type", b"overflow in enumeration values",
                      b"continued after four invalid enumerators"):
            self.assertIn(error, p.stderr)

    def test_implemented_floatn_compatibility(self):
        src = """
_Float32 f = 1.0F32;
_Float64 d = 2.0f64;
_Float32x x = 3.0F32x;
_Float64x l = 4.0F64X;
__extension__ _Float32 quiet = 5.0F32;
"""
        flags = (
            ("c23", (), b"", True),
            ("c23", ("-pedantic-errors",), b"", True),
            ("c23", ("-Wc11-c23-compat",), b"warning:", True),
            ("c23", ("-Wc11-c23-compat", "-Werror"), b"error:", False),
            ("c17", (), b"", True),
            ("c17", ("-Wc11-c23-compat",), b"warning:", True),
            ("c17", ("-pedantic",), b"warning:", True),
            ("c17", ("-pedantic-errors",), b"error:", False),
            ("c17", ("-pedantic-errors", "-Wno-c11-c23-compat"), b"", True),
        )
        for mode, extra, kind, success in flags:
            with self.subTest(mode=mode, flags=extra):
                p = self.front(src, f"-std={mode}", *extra, "-fsyntax-only")
                self.assertEqual(p.returncode == 0, success, p.stderr)
                if kind:
                    self.assertEqual(p.stderr.count(kind), 8, p.stderr)
                    self.assertEqual(p.stderr.count(b"non-standard suffix"), 4, p.stderr)
                    for ty in (b"_Float32", b"_Float64", b"_Float32x", b"_Float64x"):
                        self.assertIn(b"'" + ty + b"' type before C23", p.stderr)
                else:
                    self.assertFalse(p.stderr, p.stderr)

    def test_utf8_character_error_recovery(self):
        src = r"""
unsigned char empty = u8'';
unsigned char many = u8'ab';
unsigned char multiunit = u8'\u00ff';
unsigned char hex = u8'\x100';
unsigned char octal = u8'\777';
unsigned char scalar = u8'\uD800';
static_assert(u8'\xFF' == 255 && u8'\377' == 255 && u8'\u0000' == 0);
static_assert(_Generic(u8'a', unsigned char: 1, default: 0));
static_assert(0, "continued after all invalid characters");
"""
        p = self.front(src, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 7, p.stderr)
        for error in (b"empty character constant", b"multi-character literal",
                      b"not encodable in a single code unit", b"hex escape sequence out of range",
                      b"octal escape sequence out of range", b"invalid Unicode scalar",
                      b"continued after all invalid characters"):
            self.assertIn(error, p.stderr)

    def test_nested_fixed_enum_base_recovery(self):
        src = """
enum h : typeof(enum h { D }) { D };
enum X : typeof(enum X { A });
enum good : typeof(sizeof(enum separate { S })) { G };
static_assert(D == 0 && A == 0 && G == 0 && S == 0);
static_assert(sizeof(enum good) == sizeof(__SIZE_TYPE__));
static_assert(0, "continued after invalid nested enums");
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 7, p.stderr)
        self.assertEqual(p.stderr.count(b"declared with but defined without"), 2, p.stderr)
        self.assertEqual(p.stderr.count(b"invalid 'enum' underlying type"), 2, p.stderr)
        for error in (b"nested redefinition", b"conflicting redefinition",
                      b"continued after invalid nested enums"):
            self.assertIn(error, p.stderr)

    def test_nested_enum_initializer_recovery(self):
        src = """
enum old { A = 1 };
enum old { A = 1 + 0 * sizeof(enum old { A = 2 }) };
enum fresh { B = 2 + 0 * sizeof(enum fresh { B = 3 }) };
static_assert(A == 1 && B == 2);
static_assert(0, "continued after recursive enum bodies");
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 3, p.stderr)
        self.assertEqual(p.stderr.count(b"nested redefinition"), 2, p.stderr)
        self.assertIn(b"continued after recursive enum bodies", p.stderr)

    def test_conditional_atomic_pointee(self):
        src = """
_Atomic void *a;
_Atomic int *i;
const volatile void *q;
void *v;
#define TYPE(e, t) _Static_assert(_Generic((e), t: 1, default: 0), "conditional type")
TYPE(1 ? a : q, const volatile void *);
TYPE(1 ? q : a, const volatile void *);
TYPE(1 ? a : a, _Atomic void *);
TYPE(1 ? i : v, void *);
TYPE(1 ? i : i, _Atomic int *);
TYPE(1 ? a : 0, _Atomic void *);
"""
        invalid = """
void f(int test, int *p) {
    (void)(test ? a : i);
    (void)(test ? a : p);
    (void)(test ? i : p);
}
_Static_assert(0, "continued after incompatible atomic conditionals");
"""
        for mode in ("c17", "c23", "gnu23"):
            with self.subTest(mode=mode):
                p = self.front(src, f"-std={mode}", "-pedantic-errors", "-fsyntax-only")
                self.assertEqual(p.returncode, 0, p.stderr)
                p = self.front(src + invalid, f"-std={mode}", "-pedantic-errors", "-fsyntax-only")
                self.assertNotEqual(p.returncode, 0, p.stderr)
                self.assertEqual(p.stderr.count(b"pointer type mismatch"), 3, p.stderr)
                self.assertIn(b"continued after incompatible atomic conditionals", p.stderr)

    def test_conditional_completes_nested_record_members(self):
        src = """
struct node { int (*(*get)(void))[]; struct node *next; } outer;
void f(int test) {
    const struct node { int (*(*get)(void))[3]; struct node *next; } inner;
    static_assert(sizeof(*(test ? &outer : &inner)->get()) == 3 * sizeof(int));
    static_assert(sizeof(*(test ? &inner : &outer)->get()) == 3 * sizeof(int));
    static_assert(sizeof(*(test ? &outer : &inner)->next->get()) == 3 * sizeof(int));
    static_assert(sizeof(*inner.get()) == 3 * sizeof(int));
}
"""
        p = self.front(src, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        immutable = "void g(void) { (void)sizeof(*outer.get()); }"
        p = self.front(src + immutable, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertIn(b"incomplete", p.stderr)

    def test_gcc_attribute_probe_in_previous_c_modes(self):
        src = """
#if !defined(__has_cpp_attribute)
#error cpp attribute probe should be available in C
#endif
#if !__has_cpp_attribute(gnu::__unused__) || !__has_c_attribute(gnu::unused)
#error compiler should report supported GNU unused attributes
#endif
#if !__has_cpp_attribute(nodiscard) || __has_cpp_attribute(gnu::vector_size)
#error unsupported and supported attributes must stay distinct
#endif
[[gnu::unused]] static int bracket_annotated;
static int legacy_annotated __attribute__((unused));
__extension__ [[gnu::unused]] static int explicit_extension;
"""
        flags = (
            ("c11", (), b"", True),
            ("c11", ("-pedantic",), b"warning:", True),
            ("c11", ("-pedantic-errors",), b"error:", False),
            ("c11", ("-pedantic-errors", "-Wno-c11-c23-compat"), b"", True),
            ("c23", ("-pedantic-errors",), b"", True),
            ("c23", ("-Wc11-c23-compat",), b"warning:", True),
        )
        for mode, extra, kind, success in flags:
            with self.subTest(mode=mode, flags=extra):
                p = self.front(src, f"-std={mode}", *extra, "-Wunused-variable", "-fsyntax-only")
                self.assertEqual(p.returncode == 0, success, p.stderr)
                if kind:
                    self.assertEqual(p.stderr.count(kind), 1, p.stderr)
                    self.assertIn(b"attributes before C23", p.stderr)
                else:
                    self.assertFalse(p.stderr, p.stderr)
        p = self.front("#if __has_cpp_attribute(42)\n#endif\n", "-std=c11", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertIn(b"__has_cpp_attribute requires an identifier", p.stderr)

    def test_flexible_record_members_must_correspond(self):
        declarations = """
struct node { long a; char x; char b[]; } outer;
void f(int test) {
    struct node { long a; char x; char b[1]; } inner;
    static_assert(sizeof(outer) == sizeof(inner));
    static_assert(!__builtin_types_compatible_p(typeof(outer), typeof(inner)));
"""
        p = self.front(declarations + "}", "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        for operands in ("&outer : &inner", "&inner : &outer"):
            with self.subTest(operands=operands):
                p = self.front(declarations + f"(void)(test ? {operands}); }}",
                               "-std=c23", "-pedantic-errors", "-fsyntax-only")
                self.assertNotEqual(p.returncode, 0, p.stderr)
                self.assertIn(b"incompatible conditional arms", p.stderr)
        both = declarations.replace("b[1]", "b[]").replace("!__builtin", "__builtin")
        p = self.front(both + "static_assert(sizeof(*(test ? &outer : &inner)) == sizeof(outer)); }",
                       "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)

    def test_gnu_keyword_controls(self):
        c23 = """
#if __is_identifier(typeof) || __is_identifier(typeof_unqual) || __is_identifier(inline)
#error standard C23 spellings must stay reserved
#endif
#if !__is_identifier(asm)
#error unprefixed asm is now an identifier
#endif
int asm;
inline typeof(asm) use(void) { asm = 3; __asm__("nop"); return asm; }
"""
        old = """
#if !__is_identifier(asm) || !__is_identifier(typeof) || !__is_identifier(inline)
#error GNU spellings must be identifiers in GNU89 with -fno-asm
#endif
int asm, inline, typeof;
__typeof__(typeof) use(void) { asm = inline = typeof = 4; __asm__("nop"); return asm; }
"""
        gnu = """
#if __is_identifier(asm) || __is_identifier(typeof)
#error -fasm enables GNU keywords even with -std=c17
#endif
int v asm("global_v");
typeof(v) use(void) { asm("nop"); return v; }
"""
        for src, flags in ((c23, ("-std=gnu23", "-fno-asm")),
                           (old, ("-fno-asm", "-std=gnu89")),
                           (gnu, ("-std=c17", "-fno-asm", "-fasm"))):
            with self.subTest(flags=flags):
                p = self.front(src, *flags, "-fsyntax-only")
                self.assertEqual(p.returncode, 0, p.stderr)
        for flags in (("-std=c17",), ("-std=gnu17", "-fasm", "-fno-asm")):
            with self.subTest(flags=flags):
                p = self.front("typeof(int) v;", *flags, "-fsyntax-only")
                self.assertNotEqual(p.returncode, 0, p.stderr)

    def test_gnu_zero_array_member_compatibility(self):
        common = """
struct node { long a; char x; char b[]; } outer;
void f(int test) {
    struct node { long a; char x; char b[0]; } inner;
    static_assert(__builtin_types_compatible_p(typeof(outer), typeof(inner)));
    static_assert(sizeof(*(test ? &outer : &inner)) == sizeof(outer));
    static_assert(sizeof(*(test ? &inner : &outer)) == sizeof(outer));
    static_assert(sizeof((test ? &inner : &outer)->b) == 0);
"""
        p = self.front(common + "}", "-std=gnu23", "-Werror", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        p = self.front(common + "(void)sizeof((test ? &outer : &inner)->b); }",
                       "-std=gnu23", "-Werror", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertIn(b"incomplete", p.stderr)

    def test_large_enum_duplicate_locations_and_shadowing(self):
        for size in (3, 16, 17, 32, 33, 257):
            with self.subTest(size=size):
                names = [f"V{i}={i}" for i in range(size)]
                declaration = "enum T {\n" + ",\n".join(names)
                # Repeating the same definition is valid in C23, as is
                # introducing a different enum and a typedef in inner scopes.
                valid = declaration + "};\n" + declaration + "};\n" + (
                    "int f(void) { enum T { V0=42 }; "
                    "{typedef long V0; static_assert(sizeof(V0)==sizeof(long));} "
                    "return V0; }\nstatic_assert(V0 == 0);\n")
                p = self.front(valid, "-std=c23", "-fsyntax-only")
                self.assertEqual(p.returncode, 0, p.stderr)
                p = self.front(declaration + ",\nV0=99};\nstatic_assert(V0==0);",
                               "-std=c23", "-fsyntax-only")
                self.assertNotEqual(p.returncode, 0)
                self.assertIn(f":{size+2}:1: error: redeclaration of enumerator 'V0'".encode(), p.stderr)
                self.assertIn(b":2:1: note: previous definition of 'V0'", p.stderr)
                self.assertEqual(p.stderr.count(b"error:"), 1, p.stderr)

    def test_enum_conflicts_retain_prior_values_and_continue(self):
        src = """
enum t { first = 1 } *ptr;
void f(void) { enum t { first = 2 } *wrong = ptr; }
enum t { first = 3 };
static_assert(first == 1);
enum t { different = 1 };
enum v { same = 4, same = 5 };
enum w { same = 6 };
static_assert(same == 4);
enum ok { fine = 7 };
enum ok { fine = 7 };
static_assert(fine == 7);
static_assert(0, "continued after independent enum conflicts");
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 7, p.stderr)
        self.assertEqual(p.stderr.count(b"conflicting redefinition of enum"), 2, p.stderr)
        self.assertEqual(p.stderr.count(b"redeclaration of enumerator 'same'"), 2, p.stderr)
        for error in (b"incompatible pointer type", b"redeclaration of enumerator 'first'",
                      b"continued after independent enum conflicts"):
            self.assertIn(error, p.stderr)

    def test_static_assert_wide_truth_and_recovery(self):
        wide = """
struct record { static_assert(((_BitInt(128))1 << 64) != 0); int active; };
struct wide_record { static_assert((_BitInt(128))1 << 64); int active; };
static_assert((_BitInt(128))1 << 64);
"""
        p = self.front(wide, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        failures = """
static_assert(0, "first failure");
struct bad { static_assert(0, "record failure"); int active; };
void f(void) { static_assert(0, "block failure"); }
static_assert(0);
"""
        p = self.front(wide + failures, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error: static assertion failed"), 4, p.stderr)
        for msg in (b"first failure", b"record failure", b"block failure"):
            self.assertIn(msg, p.stderr)
        p = self.front("struct s { _Static_assert(1); int x; };",
                       "-std=c17", "-pedantic-errors", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertIn(b"omitting the string", p.stderr)

    def test_compatible_tags_are_not_identical_for_redeclarations(self):
        src = """
struct entry { int n; };
void f(void) {
    typedef struct entry *ptr;
    struct box { struct entry *p; };
    struct entry { int n; } local;
    ptr allowed = &local;
    typedef struct entry *ptr;
    struct box { struct entry *p; };
}
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(p.stderr.count(b"error:"), 2, p.stderr)
        self.assertIn(b"redefinition of typedef 'ptr'", p.stderr)
        self.assertIn(b"redefinition of struct or union 'box'", p.stderr)

    def test_record_errors_keep_original_tag_and_continue(self):
        src = """
struct sample { int value : 3; } original;
void f(void) { (void)&original.value; }
struct sample { int wrong : 2; } rejected;
struct sample { int value : 3; } same;
void g(int flag) {
    struct sample { unsigned int value : 3; } other;
    (void)(flag ? &original : &other);
}
static_assert(sizeof(original) == sizeof(same));
static_assert(0, "continued after record errors");
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 4, p.stderr)
        for error in (b"address of bit-field", b"redefinition of struct or union 'sample'", b"pointer type mismatch",
                      b"continued after record errors"):
            self.assertIn(error, p.stderr)

    def test_conflicting_object_keeps_original_binding(self):
        src = """
extern struct { int field : 2; } item;
typedef typeof(item) original_type;
extern struct { int field : 3; } item;
static_assert(__builtin_types_compatible_p(typeof(item), original_type));
extern long plain;
int plain = 3;
static_assert(_Generic(plain, long: 1, default: 0));
static_assert(0, "continued after conflicting objects");
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 3, p.stderr)
        for error in (b"conflicting declaration of 'item'", b"conflicting declaration of 'plain'",
                      b"continued after conflicting objects"):
            self.assertIn(error, p.stderr)

    def test_vla_jump_checks_continue_across_functions(self):
        src = """
void f(int bound) { goto target; int v[bound]; target:; }
void g(int bound) { goto next; typedef int array[bound]; array *v; next:; }
void h(int bound) { int v[bound]; goto valid; valid:; }
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 2, p.stderr)
        self.assertIn(b"jump to 'target'", p.stderr)
        self.assertIn(b"jump to 'next'", p.stderr)
        self.assertNotIn(b"jump to 'valid'", p.stderr)

    def test_fallthrough_statement_constraints(self):
        invalid = """
[[fallthrough]];
int [[fallthrough]] misplaced;
void f(void) { [[fallthrough]]; }
int g(int n) {
    switch (n) {
    case 0: [[fallthrough()]];
    case 1: [[fallthrough(2)]];
    case 2: [[fallthrough]]; n++;
    case 3: while (n--) { [[fallthrough]]; }
    [[fallthrough]] case 4: break;
    case 5: [[fallthrough]];
    }
    [[fallthrough]] return n;
}
static_assert(0, "continued after invalid fallthrough statements");
"""
        p = self.front(invalid, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 11, p.stderr)
        self.assertEqual(p.stderr.count(b"not preceding a case label or default label"), 3, p.stderr)
        self.assertEqual(p.stderr.count(b"does not take any arguments"), 2, p.stderr)
        for error in (b"'fallthrough' attribute at top level", b"invalid use of attribute 'fallthrough'",
                      b"continued after invalid fallthrough statements"):
            self.assertIn(error, p.stderr)
        valid = """
int f(int x, int n) {
    switch (x) {
    case 1: if (n) { [[fallthrough]]; } else { [[__fallthrough__]]; }
    case 2: { n++; [[fallthrough]]; } ;
    { case 3: n++; [[fallthrough]]; }
    default: break;
    }
    return n;
}
"""
        p = self.front(valid, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)

    def test_external_inline_modifiable_storage(self):
        valid = """
inline int late(void) { return (static int){3}; }
extern int late(void);
inline int constants(void) {
    static const int list[2] = {4, 5};
    return list[0] + *(static constexpr int[1]){2};
}
static inline int internal(void) {
    static thread_local int counter;
    return ++counter + (static int){1};
}
"""
        mode = ("-std=c23", "-pedantic-errors", "-fsyntax-only")
        p = self.front(valid, *mode)
        self.assertEqual(p.returncode, 0, p.stderr)
        bad = """
inline int named(void) { static int counter; return ++counter; }
inline int temporary(void) { return (static thread_local int){3}; }
inline int unevaluated(void) { return sizeof((static int[1]){0}); }
"""
        p = self.front(valid + bad, *mode)
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr.count(b"error:"), 3, p.stderr)
        for name in (b"named", b"temporary", b"unevaluated"):
            self.assertIn(b"inline function '" + name + b"' which is not static", p.stderr)
        p = self.front(bad, "-std=gnu23", "-fgnu89-inline", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)

    def test_extern_record_composite_is_lexically_scoped(self):
        src = """
extern struct record { int (*a)[3]; int (*b)[]; } value;
void f(void) {
    extern struct record { int (*a)[]; int (*b)[4]; } value;
    static_assert(sizeof(*value.a) == 3 * sizeof(int));
    static_assert(sizeof(*value.b) == 4 * sizeof(int));
    { extern struct record { int (*a)[]; int (*b)[]; } value;
      static_assert(sizeof(*value.b) == 4 * sizeof(int)); }
}
"""
        p = self.front(src, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        inaccessible = "void other(void) { (void)sizeof(*value.b); }"
        p = self.front(src + inaccessible, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertIn(b"incomplete", p.stderr)

    def test_numeric(self):
        src = r"""
static_assert(0b1101'0110u == 214);
static_assert(0B1'0 == 2);
static_assert(1'000'987 == 1000987);
static_assert(01'2 == 10);
static_assert(0xAB'cdULL == 43981);
static_assert(0xFFFF'FFFF'FFFF'FFFFu == ~0UL);
static_assert(0x1'F.8p+0'1 == 63);
static_assert(0'8e-0'1 == .8);
static_assert(.1'2e+1 == 1.2);
static_assert(sizeof(0x1p0f) == 4);
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        for token in ("0b1'2", "0x'8", "0'8", "1'e2", "1e'2", "1e+'2", "1.'2",
                      "0x1.2", "0x1p+", "0b102", "1'2u'3", "0x10000000000000000",
                      "0x1p0'a", "0x1'fP-0'a", "0x1.vp0", "0b1.2", "1e2'F",
                      "1.e'2", "1wl", "1wB", "1lL", "1uU", "1e0uu"):
            p = self.front(f"int n = {token};\n", "-std=c23", "-fsyntax-only")
            with self.subTest(token=token):
                self.assertNotEqual(p.returncode, 0, p.stdout)
                self.assertRegex(p.stderr, rb"input\.c:1:\d+: error:")

    def test_numeric_language_modes(self):
        for mode in ("c17", "gnu17"):
            for src in ("int n = 10'02;", "#if 10'02\n#endif\n"):
                self.assertNotEqual(self.front(src, f"-std={mode}", "-fsyntax-only").returncode, 0)
            for token in ("1wb", "1uWB"):
                for src in (f"int n = {token};", f"#if {token}\n#endif\n"):
                    for flags, kind in [((), None), (("-pedantic",), b"warning"),
                                        (("-pedantic-errors",), b"error")]:
                        p = self.front(src, f"-std={mode}", "-fsyntax-only", *flags)
                        with self.subTest(token=token, mode=mode, src=src, flags=flags):
                            self.assertEqual(p.returncode == 0, kind != b"error", p.stderr)
                            if kind:
                                self.assertIn(kind + b": ISO C does not support literal 'wb'", p.stderr)
                            else:
                                self.assertFalse(p.stderr, p.stderr)
        self.assertNotEqual(self.front("int i=0b10;", "-std=c17", "-fsyntax-only").returncode, 0)
        self.assertEqual(self.front("int i=0b10;", "-std=gnu17", "-fsyntax-only").returncode, 0)

    def test_unicode_and_digraphs(self):
        src = r"""
%:define COMBINE(a,b) a %:%: b
%:define Ω 3
static_assert(\u03a9 == 3);
static_assert(sizeof(u"\U0001F642") == 6);
static_assert(sizeof(u8"\u0000\U0001F642") == 6);
static_assert(_Generic(u8'a', unsigned char: 1, default: 0));
static_assert(u8'\xff' == 255);
static_assert(u8'\u0041' == 65);
static_assert(U'\U0001F642' == 0x1F642);
static_assert(L'\xFFFFFFFF' == -1);
static_assert('ab' == 0x6162);
static_assert('\xff' == -1);
static_assert(_Generic(("a" u8"b")+0, unsigned char *: 1, default: 0));
static_assert(sizeof(u8"a" "b") == 3);
int \u03b1<:1:> = <%0%>;
int COMBINE(a,b);
int use_it(void) { return α[0] + ab; }
// universal syntax inside a comment is not a universal character: \u110001
// UCNs inside a string do not introduce structural characters.
static_assert(sizeof(u8"\u0022\u000a\u005c") == 4);
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        for token in (r'"" "\uD800"', r'"\U00110000"', r'"\x100"', r'"\q"',
                      "u8'é'", "u'ab'", "''", r"u'\U0001f600'", r"u'\x10000'", r"L'\x100000000'"):
            p = self.front(f"int f(void){{ {token}; return 0; }}\n",
                           "-std=c23", "-fsyntax-only")
            with self.subTest(token=token):
                self.assertNotEqual(p.returncode, 0, p.stdout)
                self.assertRegex(p.stderr, rb"input\.c:1:\d+: error:")

    def test_execution_char_signedness(self):
        for flag, expected in (("-fsigned-char", -1), ("-funsigned-char", 255)):
            p = self.front(r"static_assert('\xff' == " + str(expected) + ");",
                           "-std=c23", flag, "-fsyntax-only")
            with self.subTest(flag=flag):
                self.assertEqual(p.returncode, 0, p.stderr)

    def test_identifier_validation(self):
        for src in ("int A\u0301;", "int \u212B;", "int Ω\u1100\u1161;",
                    r"int \u0061;", r"int \u0301x;", r"int \u12yx;", "int 😀;",
                    b"int \xc0\x80;", b"int \xed\xa0\x80;", b"int \xf4\x90\x80\x80;"):
            p = self.front(src, "-std=c23", "-fsyntax-only")
            with self.subTest(src=src):
                self.assertNotEqual(p.returncode, 0, p.stdout)
                self.assertRegex(p.stderr, rb"input\.c:1:\d+: error:")
        p = self.front("int Á; int Å; int Ω가; int q\u0301;",
                       "-std=c23", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)

    def test_legacy_token_modes(self):
        p = self.front("int bool; int nullptr;",
                       "-std=c17", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        p = self.front("int bool;", "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0)

    def test_physical_line_splices(self):
        src = (b"\xef\xbb\xbfint fo\\\r\n\\\ro;\r"
               b"static_assert(__LINE__ == 4);\n"
               b"static_assert(sizeof(foo) == sizeof(int));")
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        p = self.front(b"int x;\\\n\\\r\n\\\r  @", "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0)
        self.assertIn(b"input.c:4:3:", p.stderr)

    def test_line_locations_after_multiline_comments(self):
        # Both simple LF text and normalized CRLF text must preserve source
        # columns after a comment spanning otherwise invisible lines.
        for newline in (b"\n", b"\r\n", b"\r"):
            with self.subTest(newline=newline):
                src = newline.join((b"\xef\xbb\xbf/* one", b"two", b"*/ static_assert(__LINE__==3);",
                                    b"/*", b"*/  @"))
                p = self.front(src, "-std=c23", "-fsyntax-only")
                self.assertNotEqual(p.returncode, 0)
                self.assertIn(b"input.c:5:5:", p.stderr)
                self.assertNotIn(b"static assertion failed", p.stderr)

    def test_wide_record_lookup(self):
        fields = "".join(f"int f{i};" for i in range(129))
        for suffix, use, error in [
                ("int f7;", "", b"duplicate member 'f7'"),
                ("", "return p->missing;", b"unknown field 'missing'"),
                ("union { int f7; };", "return p->f7;", b"ambiguous promoted member 'f7'"),
                ("union { int extra; };", "return p->extra + p->f128;", None)]:
            src = ("struct S {" + fields + suffix + "};"
                   "int test(const struct S *p){" + use + "}")
            p = self.front(src, "-std=c23", "-fsyntax-only")
            if error:
                self.assertNotEqual(p.returncode, 0)
                self.assertIn(error, p.stderr)
            else:
                self.assertEqual(p.returncode, 0, p.stderr)

    def test_declaration_lookup_and_large_literals(self):
        # Inactive keywords must still resolve as ordinary typedef names.
        for dialect, names in (("c89", "restrict inline typeof"),
                               ("c17", "bool constexpr thread_local alignas typeof_unqual")):
            src = "".join(f"typedef int {n}; {n} x_{n};\n" for n in names.split())
            p = self.front(src, "-std=" + dialect, "-fsyntax-only")
            self.assertEqual(p.returncode, 0, p.stderr)
        # Exercise collisions and repeated allocation of types and expressions.
        src = "".join(f"typedef unsigned T{i}; T{i} v{i} = {i} + 1;\n" for i in range(600))
        src += r"""
        typedef int alpha\u03a9Z9;
        alphaΩZ9 name$with$digits42;
        static_assert(340282366920938463463374607431768211455uwb ==
                      0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFuwb);
        """
        p = self.front(src, "-std=gnu23", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        for number in ("340282366920938463463374607431768211456uwb", "0x1" + "0"*32 + "uwb"):
            p = self.front(f"int x = {number};", "-std=c23", "-fsyntax-only")
            self.assertNotEqual(p.returncode, 0)
            self.assertIn(b"integer literal exceeds 128 bits", p.stderr)

    def test_bitint_constraint_recovery_and_folding_width(self):
        src = """
unsigned _BitInt(1) ok;
_BitInt(1) signed_too_narrow;
_BitInt(-42) negative;
_BitInt(0) zero;
_BitInt(((unsigned _BitInt(128))1 << 64) + 2) beyond_u64;
long _BitInt(7) a;
_BitInt(7) short b;
_Complex _BitInt(7) c;
_BitInt(7) int d;
extern int x;
_BitInt(x) runtime_width;
_BitInt(1.0) noninteger;
static_assert(0, "continues after bad widths");
"""
        p = self.front(src, "-std=c23", "-fsyntax-only")
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(p.stderr.count(b"error:"), 11, p.stderr)
        self.assertIn(b"'signed _BitInt' argument must be at least 2", p.stderr)
        self.assertIn(b"argument '-42' is not a positive integer constant expression", p.stderr)
        self.assertIn(b"argument '0' is not a positive integer constant expression", p.stderr)
        self.assertIn(b"argument '18446744073709551618' is larger than 'BITINT_MAXWIDTH' '128'", p.stderr)
        self.assertEqual(p.stderr.count(b"argument is not an integer constant expression"), 2, p.stderr)
        self.assertIn(b"continues after bad widths", p.stderr)

    def test_fixed_enum_constraints(self):
        valid = self.front("""
enum e : short;
extern enum e external;
enum e : short { one = 1 };
enum f : typeof ((enum f : short { two = sizeof(enum f) })0, (short)0);
static_assert(sizeof(enum e) == sizeof(short) && two == sizeof(short));
""", "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(valid.returncode, 0, valid.stderr)
        bad = self.front("""
extern enum forward : int;
enum with_object : short x;
struct collision { int x; };
enum collision : int;
static_assert(sizeof(struct collision) == sizeof(int));
enum previously_fixed : unsigned;
enum previously_fixed { member };
enum other : short;
enum other : int;
enum range : unsigned char { max = 255, overflow };
enum no_underlying : const;
static_assert(0, "continues after malformed fixed enums");
""", "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertNotEqual(bad.returncode, 0)
        for text in (
            b"storage class specifier in empty declaration",
            b"underlying type may not be specified here",
            b"wrong kind of tag",
            b"declared with but defined without fixed underlying type",
            b"underlying type incompatible with previous declaration",
            b"overflow in enumeration values",
            b"no 'enum' underlying type specified",
            b"continues after malformed fixed enums",
        ):
            self.assertIn(text, bad.stderr)

    def test_bitint_width_and_rank(self):
        src = Path(__file__).with_name("bitint_types.c").read_bytes()
        p = self.front(src, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
        for src in (
            "_BitInt(1) x;",
            "unsigned _BitInt(0) x;",
            "_BitInt(1.0) x;",
            "int n; _BitInt(n) x;",
            "signed unsigned _BitInt(2) x;",
            "static_assert(((_BitInt(9))255 + (_BitInt(9))1) == -256);",
            "static_assert((-((_BitInt(9))-256)) == -256);",
            "static_assert((((_BitInt(9))-256) / -1wb) == -256);",
            "static_assert(((_BitInt(9))2 << 7) == -256);",
            "static_assert(((_BitInt(9))1 >> 9) == 0);",
            "static_assert(((_BitInt(9))-255 - (_BitInt(9))2) == 255);",
            "static_assert(((_BitInt(9))128 * (_BitInt(9))2) == -256);",
            "static_assert(((_BitInt(9))-1 << 0) == -1);",
            "typedef _BitInt(128) W; static_assert(((W)1<<126) + ((W)1<<126));",
            "typedef _BitInt(128) W; static_assert(((W)1<<100) * ((W)1<<100) == 0);",
            "typedef _BitInt(128) W; static_assert(-((W)((unsigned _BitInt(128))1<<127)));",
            "static_assert((_BitInt(9))256.0 == -256);",
            "static_assert((_BitInt(9))-257.0 == 255);",
            "static_assert((unsigned _BitInt(9))-1.0 == 511);",
            "static_assert((unsigned _BitInt(128))0x1p128L == 0);",
        ):
            p = self.front(src, "-std=c23", "-pedantic-errors", "-fsyntax-only")
            with self.subTest(src=src):
                self.assertNotEqual(p.returncode, 0, p.stdout)
                self.assertRegex(p.stderr, rb"input\.c:1:\d+: error:")

    def test_signed_constant_boundaries_and_lazy_arms(self):
        p = self.front(r"""
typedef signed _BitInt(9) B9;
static_assert((B9)127 + (B9)128 == 255);
static_assert((B9)-255 - (B9)1 == -256);
static_assert((B9)128 * (B9)-2 == -256);
static_assert((B9)127 << 1 == 254);
static_assert((B9)-256 >> 5 == -8);
static_assert((B9)-256.75L == -256);
static_assert((B9)255.75L == 255);
static_assert((unsigned _BitInt(9))-0.75L == 0);
static_assert((signed _BitInt(128))-0x1p127L == (signed _BitInt(128))((unsigned _BitInt(128))1 << 127));
static_assert(((unsigned _BitInt(9))1 << 8) * (unsigned _BitInt(9))2 == 0);
static_assert(1 || ((B9)128 * (B9)2));
static_assert((1 ? 17 : ((B9)255 + (B9)1)) == 17);
""", "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)

    def test_gnu_signed_left_shift_ice(self):
        src = r"""
enum { A = -1 << 31, B = 1 << 31 };
static int value = -1 << 31;
_Static_assert(A == (-2147483647-1) && A == B, "GNU wrapping shift");
"""
        for mode in ("gnu99", "gnu23"):
            p = self.front(src, f"-std={mode}", "-fsyntax-only")
            self.assertEqual(p.returncode, 0, p.stderr)
        for options in (("-std=c23",), ("-std=gnu99", "-pedantic-errors")):
            p = self.front(src, *options, "-fsyntax-only")
            self.assertNotEqual(p.returncode, 0)
            self.assertIn(b"signed left shift", p.stderr)
        for invalid in ("1 << 32", "1 << -1", "-2147483647 - 2"):
            p = self.front(f"enum {{ A = {invalid} }};",
                           "-std=gnu99", "-fsyntax-only")
            self.assertNotEqual(p.returncode, 0, p.stdout)

    def test_integer_type_identity_and_rank(self):
        src = Path(__file__).with_name("int_ranks.c").read_bytes()
        p = self.front(src, "-std=c23", "-pedantic-errors", "-fsyntax-only")
        self.assertEqual(p.returncode, 0, p.stderr)
