"""Direct x64 literal stores: no widening, qword truncation, or indexing changes."""
import ctypes
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

aircc, hostcc = (str(Path(arg).resolve()) for arg in sys.argv[1:])
# Include qwords which would be changed by blindly storing an imm32 and
# values whose truncated byte/word/dword differs from their wide value.
constants = (0, 0x7f, 0x80, 0x80000000, 0xffffffff, 0x100000001,
             0xffffffff80000000, 0xffffffffffffffff, 0x1234567887654321,
             0x7fffffff, 0xffffffff7fffffff)
types = {1: "unsigned char", 2: "unsigned short", 4: "unsigned",
         8: "unsigned long long"}
arr = ctypes.c_ubyte * 640
with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    functions = {}
    code = []
    for width, ctype in types.items():
        for i, val in enumerate(constants):
            for form in ("base", "index", "field"):
                name = f"w{width}_{i}_{form}"
                dst = {"base": "*p", "index": "p[n]", "field": f"p[{136//width}]"}[form]
                code.append(f"void {name}(volatile {ctype} *p, long n)"
                            f" {{ {dst} = ({ctype})0x{val:x}ULL; }}")
                functions[name] = (width, val, form)
    # Force base, index and an unrelated 64-bit value to survive the store
    # and a call across compilers. Exercise a large local frame separately.
    code.append("""
        typedef unsigned long long u64;
        extern void observe(volatile u64 *, long, u64);
        u64 live(volatile u64 *p, long n, u64 x) {
            p[n] = 0xffffffff80000000ULL;
            observe(p, n, x);
            return x ^ p[n];
        }
        unsigned frame_probe(unsigned which) {
            volatile unsigned char bytes[6144];
            bytes[17] = 0x81;
            bytes[4096] = 0xfe;
            return bytes[which];
        }
    """)
    Path("observer.c").write_text("""
        typedef unsigned long long u64;
        void observe(volatile u64 *p, long n, u64 x) {
            p[n] = p[n] == 0xffffffff80000000ULL ? x + p[-n] : 0;
        }
    """)
    Path("stores.c").write_text("\n".join(code))
    for level in ("0", "2"):
        subprocess.run([aircc, "-O" + level, "-fPIC", "-c", "stores.c", "-o", "stores.o"],
                       check=True)
        so = Path(f"stores{level}.so").resolve()
        subprocess.run([hostcc, "-shared", "-fPIC", "observer.c", "stores.o", "-o", so], check=True)
        lib = ctypes.CDLL(str(so))
        for name, (width, val, form) in functions.items():
            fn = getattr(lib, name)
            fn.argtypes = [ctypes.c_void_p, ctypes.c_long]
            fn.restype = None
            for n in (-5, 0, 7):
                data = arr(*([0xa5] * 640))
                pos = 256 + {"base": 0, "index": n * width, "field": 136}[form]
                expected = bytearray(data)
                expected[pos:pos + width] = val.to_bytes(8, "little")[:width]
                fn(ctypes.byref(data, 256), n)
                assert bytes(data) == expected, (level, name, n)
        live = lib.live
        live.argtypes = [ctypes.c_void_p, ctypes.c_long, ctypes.c_uint64]
        live.restype = ctypes.c_uint64
        seed = 0xfedcba9876543210
        for n in (-5, 5):
            words = (ctypes.c_uint64 * 32)(*range(32))
            addr = ctypes.byref(words, 16 * 8)
            before = list(words)
            before[16+n] = (seed + words[16-n]) % 2**64
            assert live(addr, n, seed) == seed ^ before[16+n]
            assert list(words) == before
        assert lib.frame_probe(17) == 0x81 and lib.frame_probe(4096) == 0xfe
        if level == "2":
            dis = subprocess.check_output(["objdump", "-d", "--no-show-raw-insn",
                                           "stores.o"], text=True)
            for name in ("w1_1_base", "w2_1_index", "w4_1_field", "w8_1_base"):
                func = dis.split("<" + name + ">:", 1)[1].split("\n\n", 1)[0]
                assert re.search(r"\bmov[bwlq]?\s+\$0x7f,[^%\n]*\(", func), (name, func)
