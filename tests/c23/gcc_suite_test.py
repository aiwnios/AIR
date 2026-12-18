#!/usr/bin/env python3
"""Independent harness controls; never labelled as upstream or AIR passes."""
import pathlib
import tempfile
import unittest
import gcc_suite as suite

class GccSuiteTest(unittest.TestCase):
    def test_selectors_are_not_silently_ignored(self):
        for text in ('/* { dg-do run { target powerpc*-*-* } } */',
                     '/* { dg-final { scan-assembler "foo" } } */',
                     '/* { dg-error "invalid" "" { target *-*-* } .-1 } */',
                     '/* { dg-options "-fplugin=/tmp/whatever" } */'):
            with self.subTest(text=text), self.assertRaises(suite.Skip):
                suite.plan("gcc.dg/c23-unit.c", text)

    def test_unreviewed_binaries_never_execute(self):
        with self.assertRaises(suite.Skip):
            suite.plan("gcc.dg/c23-new.c", '/* { dg-do run } */')
        with self.assertRaises(suite.Skip):
            suite.plan("gcc.c-torture/execute/pr999999.c", "")

    def test_full_scope_uses_compile_default_but_does_not_run_unknown_binary(self):
        self.assertEqual(suite.plan("gcc.dg/standalone.c", "int x;", "all-c")[0], "compile")
        self.assertEqual(suite.plan("gcc.c-torture/compile/other.c", "int x;", "all-c")[0], "assemble")
        with self.assertRaises(suite.Skip):
            suite.plan("gcc.target/i386/arch.c", "int x;", "all-c")
        with self.assertRaises(suite.Skip):
            suite.plan("gcc.c-torture/execute/new.c", "int main(void){return 0;}", "all-c")

    def test_exit_zero_alone_is_not_a_pass(self):
        for phase in ("compile","assemble","preprocess","link","run"):
            with self.subTest(phase=phase):
                status, _, _ = suite.test_one("/bin/true", "t.c", b"int x;", phase, [], [], [], 5)
                self.assertEqual(status, "FAIL")

    def test_diagnostic_checks_location_severity_multiplicity_and_status(self):
        expected = [(2,"error","expected")]
        with tempfile.TemporaryDirectory() as d:
            fake = pathlib.Path(d) / "cc"
            for line, severity, count, code, result in [(2,"error",1,1,"PASS"),
                    (1,"error",1,1,"FAIL"), (2,"warning",1,1,"FAIL"),
                    (2,"error",2,1,"FAIL"), (2,"error",1,0,"FAIL")]:
                fake.write_text("#!/bin/sh\n" + (f'echo "$2:{line}:2: {severity}: expected";\n' * count) + f"exit {code}\n")
                fake.chmod(0o755)
                status, _, _ = suite.test_one(str(fake),"t.c",b"int x;","compile",[],expected,[],5)
                self.assertEqual(status,result)
if __name__ == "__main__":
    unittest.main()
