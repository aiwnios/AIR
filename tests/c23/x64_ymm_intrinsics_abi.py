#!/usr/bin/env python3
"""YMM SysV interop checks; run on Linux x86-64 supporting AVX2."""
from pathlib import Path
import tempfile
import sys
import subprocess as sp
air=Path(sys.argv[1]).resolve()
gcc=sys.argv[2] if len(sys.argv)>2 else 'gcc'
with tempfile.TemporaryDirectory() as td:
    d=Path(td)
    here=Path(__file__).with_name('x64-intrinsics')
    for name in ('ycaller.c','ycallee.c'):
        (d/name).write_bytes((here/name).read_bytes())
    for cc,id in ((air,'air'),(gcc,'gcc')):
        for name in ('ycaller','ycallee'):
            sp.run([cc,'-O2','-mavx2','-ffp-contract=off','-c',name+'.c','-o',id+name+'.o'],cwd=d,check=True)
    for a in ('air','gcc'):
        for b in ('air','gcc'):
            sp.run([gcc,a+'ycallee.o',b+'ycaller.o','-o','case'],cwd=d,check=True)
            sp.run([d/'case'],check=True)
