#!/usr/bin/env python3
"""Regression against reintroducing the removed dead branches/helpers."""
import os
from pathlib import Path
import unittest

INCLUDE = os.environ.get("AIRC23_INCLUDE")
FRONTEND = Path(INCLUDE).parent if INCLUDE else None


@unittest.skipUnless(FRONTEND and FRONTEND.is_dir(), "set AIRC23_INCLUDE to the bundled headers")
class DeadCodeTests(unittest.TestCase):
    def test_emit_modes_are_handled_once(self):
        text = (FRONTEND / "main.c").read_text()
        self.assertEqual(text.count('"--emit-air-asm"'), 1)
        self.assertEqual(text.count('"--emit-air-obj"'), 1)

    def test_unused_letter_helper_is_gone(self):
        text = (FRONTEND / "lex.c").read_text()
        self.assertNotIn("static bool letter(", text)


if __name__ == "__main__":
    unittest.main()
