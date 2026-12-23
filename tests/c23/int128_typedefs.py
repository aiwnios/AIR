"""Verify native GNU 128-bit typedefs without headers and as real typedefs."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

CHECK = r"""
#if defined(__int128_t) || defined(__uint128_t)
#error 128-bit GNU typedefs must not be macros
#endif
_Static_assert(__SIZEOF_INT128__ == 16, "native width macro");
_Static_assert(sizeof(__int128_t) == 16 && sizeof(__uint128_t) == 16, "width");
_Static_assert(_Alignof(__int128_t) == 16 && _Alignof(__uint128_t) == 16, "alignment");
_Static_assert(__builtin_types_compatible_p(__int128_t, __int128), "signed spelling");
_Static_assert(__builtin_types_compatible_p(__uint128_t, unsigned __int128), "unsigned spelling");
"""

MUL = r"""
__uint128_t mul128(unsigned long a, unsigned long b) {
    volatile __uint128_t product = (__uint128_t)a * (__uint128_t)b;
    return product;
}
__int128_t signed_divmod(__int128_t a, __int128_t b) {
    return a / b + a % b;
}
"""

MAIN = r"""
extern __uint128_t mul128(unsigned long, unsigned long);
extern __int128_t signed_divmod(__int128_t, __int128_t);
int main(void) {
    volatile unsigned long lo = ~0ul, factor = 2;
    __uint128_t product = mul128(lo, factor);
    if ((unsigned long)(product >> 64) != 1 || (unsigned long)product != lo - 1)
        return 1;
    volatile __int128_t a = -(((__int128_t)1 << 100) + 5), b = 8;
    if (signed_divmod(a, b) != -(((__int128_t)1 << 97) + 5))
        return 2;
    return 0;
}
"""


def run(cmd, ok=True, diagnostic=""):
    p = sp.run(cmd, capture_output=True, text=True, timeout=30)
    if (p.returncode == 0) != ok or diagnostic not in p.stderr:
        raise RuntimeError(f"{cmd}: {p.returncode}\n{p.stdout}{p.stderr}")


def main(aircc):
    with tempfile.TemporaryDirectory(prefix="air-int128-typedefs-") as work:
        d = Path(work)
        provider, caller, obj, exe = (d / n for n in ("mul.c", "main.c", "mul.o", "app"))
        provider.write_text(CHECK + MUL)
        caller.write_text(CHECK + MAIN)
        for std, opt in (("gnu17", "-O0"), ("c23", "-O2")):
            flags = [aircc, "-std=" + std, "-nostdinc", opt]
            run([*flags, "-c", provider, "-o", obj])
            run([*flags, caller, obj, "-o", exe])
            run([exe])

        header = d / "compat128.h"
        header.write_text(
            "typedef __int128 __int128_t;\n"
            "typedef unsigned __int128 __uint128_t;\n")
        caller.write_text("#include <compat128.h>\n" + CHECK)
        run([aircc, "-std=gnu17", "-nostdinc", "-isystem", d, "-fsyntax-only", caller])
        caller.write_text("typedef unsigned long __uint128_t;\n")
        run([aircc, "-std=gnu17", "-nostdinc", "-fsyntax-only", caller],
            ok=False, diagnostic="redefinition of typedef '__uint128_t'")

        # A recognized frontend target is not automatically a wide ABI
        # target. Use syntax-only controls so no cross toolchain is needed.
        for target in ("riscv64-linux-gnu", "wasm32-wasi"):
            flags = [aircc, "--target=" + target, "-nostdinc", "-fsyntax-only"]
            caller.write_text("int narrow;\n")
            run([*flags, caller])
            # The GNU 128-bit typedef names exist on every LP64 target (like the
            # RV64/AArch64 toolchains), but the wide ABI is still target-limited:
            # only 32-bit targets reject the name itself.
            wide_ok = target != "wasm32-wasi"
            for name in ("__int128_t", "__uint128_t"):
                caller.write_text(name + " value;\n")
                run([*flags, caller], ok=wide_ok, diagnostic="" if wide_ok else name)
    print("GNU 128-bit typedefs: bare C/GNU, arithmetic/ABI, header and target controls passed")


if __name__ == "__main__":
    main(sys.argv[1])
