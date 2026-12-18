#!/usr/bin/env python3
"""Pure unit controls for full-corpus RUN extraction and result matching."""
from pathlib import Path
import subprocess as sp
import unittest

from full import (Skip, check_diagnostics, directives, expectations, gates,
                  mode_and_target, translate)

SRC = Path("/upstream/clang/test/C/case.c")
TOOLS = dict(clang="/usr/bin/clang", clang_include="/reference/headers",
             aircc="/tmp/aircc", air_include="/candidate/include")

class FullAudit(unittest.TestCase):
    def plan(self, tokens, path=SRC):
        return translate(tokens,path,*mode_and_target(tokens,path),TOOLS)

    def test_continuations_and_features(self):
        cases, constraints = directives(
            "// REQUIRES: system-linux\n// UNSUPPORTED: system-darwin\n"
            "// RUN: %clang_cc1 -E \\\n// RUN: %s | FileCheck %s\n"
            "  # RUN: %clang -fsyntax-only %s\n")
        self.assertEqual(len(cases),2)
        self.assertEqual(cases[0][0],3)
        self.assertIn("%s | FileCheck %s",cases[0][1])
        gates(constraints)
        with self.assertRaises(Skip): gates([("XFAIL","*")])
        with self.assertRaises(Skip): gates([("UNSUPPORTED","new_clang_feature")])

    def test_candidate_keeps_dialect_and_verifier_outside_argv(self):
        p=self.plan("%clang_cc1 -verify=expected,gnu -std=gnu11 -x c -include %S/Inputs/a.h %s".split())
        self.assertIn("-std=gnu11",p.candidate)
        self.assertIn("-x",p.candidate)
        self.assertIn("-fsyntax-only",p.candidate)
        self.assertIn("/upstream/clang/test/C/Inputs/a.h",p.candidate)
        self.assertEqual(p.verify,["-verify=expected,gnu"])
        self.assertEqual(p.prefixes,["expected","gnu"])
        self.assertNotIn(p.verify[0],p.candidate)

    def test_shared_c2y_dialects_and_pedantic_controls_are_forwarded(self):
        for mode in ("c2y", "gnu2y"):
            for flag in ("-pedantic", "-Wpedantic", "-Wno-pedantic"):
                with self.subTest(mode=mode, flag=flag):
                    p=self.plan(f"%clang_cc1 -verify -std={mode} {flag} %s".split())
                    for command in (p.oracle, p.candidate):
                        self.assertIn(f"-std={mode}",command)
                        self.assertIn(flag,command)
                    self.assertEqual(p.verify,["-verify"])

    def test_not_and_filecheck(self):
        p=self.plan("not %clang_cc1 -E %s 2>&1 | FileCheck %s --check-prefix=ERR --strict-whitespace".split())
        self.assertEqual(p.check,[str(SRC),"--check-prefix=ERR","--strict-whitespace"])
        self.assertTrue(p.negative and p.merge)

    def test_ineligible_operations_are_never_replayed(self):
        for raw in (
            "%clang_cc1 -emit-llvm %s | FileCheck %s",
            "%clang -o %t %s && %t",
            "%clang -target x86_64-apple-darwin -fsyntax-only %s",
            "%clang -std=c++23 -fsyntax-only %s",
            "%clang -fsyntax-only %s -Xclang -load",
            "%clang_cc1 -verify -Wunmapped-flag %s",
            "%clang_cc1 -E -fsyntax-only %s",
            "%clang_cc1 -E %s | FileCheck %s --input-file=/dev/null",
        ):
            with self.subTest(raw=raw), self.assertRaises(Skip):
                self.plan(raw.split())

    def test_diagnostic_message_and_multiplicity(self):
        text="// EXPECT: unrelated\n// expected-error@-1 2 {{required}}\n"
        e=expectations(SRC,text,["expected"])
        right=f"{SRC}:1:3: error: required\n"
        wrong=f"{SRC}:1:3: error: different\n"
        def proc(err):
            return sp.CompletedProcess([],1,b"",err.encode())
        self.assertEqual(check_diagnostics(proc(right*2),e),"")
        self.assertIn("missing",check_diagnostics(proc(right+wrong),e))
        self.assertIn("unexpected",check_diagnostics(proc(right*3),e))
        self.assertIn("unexpected exit",check_diagnostics(proc("error: required"),e))

    def test_verify_posix_regex_keeps_literals_anchors_and_multiplicity(self):
        text = ("// expected-error-re@2 2 {{{{^}}bad.[{{[[:digit:]]+}}] "
                "{{(red|blue)}}{{$}}}} expected-note@2 {{keep this note}}\n")
        expected = expectations(SRC, text, ["expected"])
        note = f"{SRC}:2: note: keep this note\n"

        def result(first, second, *, where=2, extra=""):
            text = (f"{SRC}:2: error: {first}\n{SRC}:{where}: error: {second}\n"
                    f"{note}{extra}")
            return check_diagnostics(sp.CompletedProcess([], 1, b"", text.encode()), expected)

        self.assertEqual(result("bad.[12] red", "bad.[9] blue"), "")
        for bad in ("bad![9] red", "bad.[z] red", "bad.[9] green",
                    "prefixed bad.[9] blue", "bad.[9] blue extra"):
            with self.subTest(bad=bad):
                self.assertIn("missing", result("bad.[12] red", bad))
        self.assertIn("missing", result("bad.[12] red", "bad.[9] blue", where=3))
        self.assertIn("unexpected", result("bad.[12] red", "bad.[9] blue", extra=note))

    def test_verify_nonportable_regex_is_skipped(self):
        for regex in (r"(a)\1", r"\w+", r"(?=a)a", "["):
            with self.subTest(regex=regex), self.assertRaises(Skip):
                expectations(SRC, "// expected-error-re {{{{" + regex + "}}}}",
                             ["expected"])

if __name__=="__main__":
    unittest.main()
