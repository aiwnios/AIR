"""Preserve a live source while selecting x86-64 add/sub immediate instructions."""
import ctypes
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cc, hostcc = (str(Path(arg).resolve()) for arg in sys.argv[1:])
# Both disp8/disp32 transitions and the non-negatable signed displacement.
constants = (-2147483648, -2147483647, -129, -128, -127, -1,
             1, 126, 127, 128, 129, 2147483647, 2147483648)
inputs = (0, 1, 2**31 - 1, 2**31, 2**32, 2**63 - 1, 2**63, 2**64 - 1,
          0x13579BDF2468ACE0)
mask = 2**64 - 1

with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    functions = {}
    for operation in ("add", "sub"):
        for i, const in enumerate(constants):
            functions[f"{operation}_{i}"] = (operation, const)
    Path("functions.c").write_text("".join(
        f"unsigned long long {name}(unsigned long long x) "
        f"{{ return x ^ (x {'+' if op == 'add' else '-'} ({c}LL)); }}\n"
        for name, (op, c) in functions.items()))
    for opt in ("-O0", "-O2"):
        subprocess.run([cc, opt, "-fPIC", "-c", "functions.c", "-o", "functions.o"], check=True)
        so = Path(f"lib{opt[2:]}.so").resolve()
        subprocess.run([hostcc, "-shared", "functions.o", "-o", so], check=True)
        lib = ctypes.CDLL(str(so))
        for name, (op, c) in functions.items():
            fn = getattr(lib, name)
            fn.argtypes = [ctypes.c_ulonglong]
            fn.restype = ctypes.c_ulonglong
            for x in inputs:
                expected = x ^ ((x + (c if op == "add" else -c)) & mask)
                assert fn(x) == expected, (opt, name, x)
        # Each chosen symbol still needs the old source for the XOR. Require
        # the non-destructive arithmetic, without depending on register names.
        if opt == "-O2":
            for name in ("add_8", "sub_8"):
                dis = subprocess.check_output(["objdump", "-d", "--no-show-raw-insn",
                                               f"--disassemble={name}", "functions.o"], text=True)
                assert re.search(r"\blea\w*\s+-?0x7f\(", dis), (name, dis)
