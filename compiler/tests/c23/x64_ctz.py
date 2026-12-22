"""Test baseline x64 trailing-zero selection without assuming BMI1 or GCC zero semantics."""
import ctypes
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cc, hostcc = (str(Path(arg).resolve()) for arg in sys.argv[1:])
fixture = """
int low32(unsigned long long x) { return __builtin_ctz((unsigned)x); }
int word(unsigned long x) { return __builtin_ctzl(x); }
int wide(unsigned long long x) { return __builtin_ctzll(x); }
int zero32(void) { return __builtin_ctz(0); }
int zero64(void) { return __builtin_ctzll(0); }
int branch(unsigned long long x) { return __builtin_ctzll(x) == 10 ? -3 : 7; }
"""
samples = [0, (1 << 64) - 1, 0x1234567887654320, 0xFFFFFFFF00000000]
samples += [1 << i for i in range(64)]
samples += [(0xF1A2B3C4D5E60789 & -(1 << i)) | (1 << i) for i in range(64)]

with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    Path("fixture.c").write_text(fixture)
    for opt in ("-O0", "-O2"):
        subprocess.run([cc, opt, "-fPIC", "-c", "fixture.c", "-o", "fixture.o"], check=True)
        so = Path(f"ctz{opt[2:]}.so").resolve()
        subprocess.run([hostcc, "-shared", "fixture.o", "-o", so], check=True)
        lib = ctypes.CDLL(str(so))
        for name, width in (("low32", 32), ("word", 64), ("wide", 64), ("branch", 64)):
            fn = getattr(lib, name)
            fn.argtypes = [ctypes.c_ulonglong]
            fn.restype = ctypes.c_int
            for sample in samples:
                x = sample & ((1 << width) - 1)
                expected = (x & -x).bit_length() - 1 if x else width
                if name == "branch":
                    expected = -3 if expected == 10 else 7
                assert fn(sample) == expected, (opt, name, sample)
        assert lib.zero32() == 32 and lib.zero64() == 64
        dis = subprocess.check_output(["objdump", "-d", "--no-show-raw-insn",
                                       "fixture.o"], text=True)
        assert len(re.findall(r"\bbsf\w*\s", dis)) == 4, dis
        assert len(re.findall(r"\bcmove\w*\s", dis)) == 4, dis
        assert not re.search(r"\btzcnt\w*\s", dis), dis
