#!/usr/bin/env python3
"""Bound recursive-descent C expression nesting (no host compiler involved)."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

FRONT = os.environ.get("AIR_C23_FRONTEND")


@unittest.skipUnless(FRONT, "set AIR_C23_FRONTEND to the native frontend executable")
class ExpressionDepthTests(unittest.TestCase):
    def front(self, src):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "input.c"
            path.write_text(src)
            return sp.run([FRONT, "-std=c23", "-fsyntax-only", str(path)],
                          capture_output=True, timeout=30)

    def assert_bounded(self, src):
        p = self.front(src)
        # A signal (negative returncode) is the stack-overflow bug; the bound
        # must instead report an ordinary diagnostic and exit.
        self.assertGreaterEqual(p.returncode, 0, p.stderr)
        self.assertNotEqual(p.returncode, 0, p.stderr)
        self.assertIn(b"expression nesting exceeds implementation limit", p.stderr)

    def test_ordinary_expression_still_parses(self):
        p = self.front("int f(void) { return ((((1 + 2)))); }\n")
        self.assertEqual(p.returncode, 0, p.stderr)

    def test_prefix_and_postfix_first_bytes(self):
        r = self.front("""
struct S { int field; };
int id(int n) { return n; }
int f(int *v, struct S *p, int a) {
    struct S s = *p;
    int x = +v<:0:> - -v[1] + id(a) + p->field + s.field;
    int *q = &x;
    x += *q + ~a + !a + sizeof(*q) + alignof(int) + _Alignof(int);
    x += ++a + __alignof__(int);
    x += a++; x += --a; x += a--;
    return (x < a) + x;
}
""")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_deep_parentheses(self):
        self.assert_bounded("int x = " + "(" * 10000 + "1" + ")" * 10000 + ";\n")

    def test_deep_unary_chain(self):
        self.assert_bounded("int x = " + "!" * 10000 + "1;\n")

    def test_deep_conditional_chain(self):
        self.assert_bounded("int x = " + "1 ? 1 : " * 10000 + "1;\n")


if __name__ == "__main__":
    unittest.main()
