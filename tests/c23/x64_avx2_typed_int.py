#!/usr/bin/env python3
"""Independent GCC/AIR bitwise/ABI oracle for typed 256-bit integer intrinsics."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

root = Path(__file__).resolve().parent
compiler = str(Path(sys.argv[1]).resolve())
cc = sys.argv[2] if len(sys.argv) > 2 else 'gcc'
# Do not execute AVX2 on hosts without this CPU feature.
if 'avx2' not in Path('/proc/cpuinfo').read_text().split():
    print('skip: host does not advertise AVX2')
    sys.exit(77)

with tempfile.TemporaryDirectory() as d:
    d = Path(d)
    for opt in ('-O0', '-O2', '-O3'):
        obj, exe = d / 'packed.o', d / 'test'
        sp.run([compiler, opt, '-mavx2', '-c', root/'x64-intrinsics/typed_avx2_int.c', '-o', obj], check=True)
        sp.run([cc, '-O2', '-mavx2', root/'x64-intrinsics/typed_avx2_int_oracle.c', obj, '-o', exe], check=True)
        sp.run([exe], check=True)
        if opt == '-O2':
            symbols = sp.check_output(['nm', '-S', str(obj)], text=True)
            assert '_mm256_' not in symbols, symbols
    for flag in ('-fsigned-char', '-funsigned-char'):
        sp.run([compiler, '-O2', '-mavx2', flag, '-c', root/'x64-intrinsics/typed_avx2_int.c', '-o', obj], check=True)
        sp.run([cc, '-O2', '-mavx2', flag, root/'x64-intrinsics/typed_avx2_int_oracle.c', obj, '-o', exe], check=True)
        sp.run([exe], check=True)
