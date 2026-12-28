"""Fresh-workspace name introspection through the script and evaluator entry points."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

exe = str(Path(sys.argv[1]).resolve())
setup = """Alfa←4
Alpine←2 4
Delta←{⍵+1}
Doppel←Delta
Dsum←+/
Lookup←{Alfa←7 ⋄ LocalName←⍵ ⋄ (⎕NC 'LocalName'),(⎕NC '#.LocalName'),⎕NC '#.Alfa'}
Names←{LocalName←⍵ ⋄ 'L' ⎕NL 2}
"""
checks = [
    ("⎕NC 'Alfa'", "2"), ("⎕nc 'Delta'", "3"), ("⎕NC 'alfa'", "0"),
    ("⎕NC '00bad'", "¯1"), ("⎕NC 'a b'", "¯1"), ("⎕NC '#.Alpine'", "2"),
    ("⎕NC 3 6⍴'Alfa  Delta miss  '", "2 3 0"), ("⍴⎕NC 'Alfa'", "1"),
    ("⎕NC ⊂'Delta'", "3.2"), ("⎕NC 'Alfa' 'Dsum' 'Doppel' 'none'", "2.1 3.3 3.2 0"),
    ("⍴⎕NC 0 3⍴'aaa'", "0"), ("Lookup 22", "2 0 2"),
    ("(Names 22)≡1 9⍴'LocalName'", "1"), ("⎕NC 'LocalName'", "0"),
    ("('A' ⎕NL 2)≡2 6⍴'Alfa  Alpine'", "1"), ("('D' ⎕nl 3.2)≡2 6⍴'Delta Doppel'", "1"),
    ("('D' ⎕NL 3.3)≡1 4⍴'Dsum'", "1"), ("('AD' ⎕NL ¯2 3.3)≡'Alfa' 'Alpine' 'Dsum'", "1"),
    ("⍴'z' ⎕NL 2", "0 0"), ("⍴'z' ⎕NL ¯3", "0"),
    ("⎕NC ⌽'aflA'", "2"), ("⎕NC 2 3⍴'foo123'", "0 ¯1"),
]
errors = [
    ("⎕NC 7", "DOMAIN ERROR"), ("⎕NC 2 2 1⍴'abcd'", "RANK ERROR"),
    ("⎕NC 'a.b'", "UNSUPPORTED"), ("⎕NC '⎕IO'", "UNSUPPORTED"),
    ("⎕NL 7", "UNSUPPORTED"), ("2 ⎕NL 3", "DOMAIN ERROR"),
    ("⎕NL 2 2⍴2", "RANK ERROR"), ("⎕NL 'x'", "DOMAIN ERROR"),
]
for args in (["--ref"], ["--force-jit"], ["--force-jit","--no-idioms"]):
    with tempfile.TemporaryDirectory() as td:
        src=Path(td)/'names.apl'
        src.write_text(setup+''.join('⎕←'+e+'\n' for e,_ in checks))
        p=sp.run([exe,*args,src],text=True,capture_output=True,check=True)
        for actual,(expr,expected) in zip(p.stdout.splitlines(), checks, strict=True):
            assert actual.strip()==expected, (args,expr,actual,expected)
        for expr,err in errors:
            p=sp.run([exe,*args,'-e',expr],text=True,capture_output=True)
            assert p.returncode and err in p.stderr, (args,expr,p.returncode,p.stderr)
print(f"workspace name queries: {len(checks)+len(errors)} × 3 evaluator modes passed")
