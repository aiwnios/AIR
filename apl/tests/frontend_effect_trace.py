#!/usr/bin/env python3
"""Check exact stdout order/count in compiled AIRPL, including the stencil gate."""
import subprocess
import sys

airpl = sys.argv[1]
cases = [
    ("Z←(⌽(⎕←11))+(⌽(⎕←22)) ⋄ 0", "22\n11\n0\n"),
    ("Z←+/⌽(⎕←99) ⋄ 0", "99\n0\n"),
    ("Z←(⎕←11)⊢(⎕←22) ⋄ 0", "22\n11\n0\n"),
    ("F←{⎕←⍵ ⋄ ⍵} ⋄ Z←⌽F 9 ⋄ 0", "9\n0\n"),
    ("G←3 64⍴0=2|⍳192 ⋄ F←{⎕←⍵ ⋄ ~⍵} ⋄ ≢ F G", None),
]
for expr, expected in cases:
    results = []
    for mode in ([], ["--no-idioms"], ["--ref", "--no-idioms"]):
        r = subprocess.run([airpl, *mode, "-e", expr], text=True,
                           encoding="utf-8", capture_output=True, timeout=30)
        assert r.returncode == 0 and not r.stderr, (expr, mode, r.returncode, r.stderr)
        results.append(r.stdout.replace("\r\n", "\n"))
    assert results[0] == results[1] == results[2], (expr, results)
    if expected is not None:
        assert results[0] == expected, (expr, results[0], expected)
print("frontend effect traces: 5 cases × 3 modes PASS")
