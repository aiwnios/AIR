"""Structural and differential tests for the experimental native output inliner.

Pass the experiment-enabled aircc and a host C compiler. The test deliberately
requires activation so a stock build cannot silently pass.
"""
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile


SOURCE = r"""
typedef unsigned long U;
static unsigned classify(const unsigned *p, U *out) {
    unsigned x = *p;
    if (x & 1) { *out = (U)x * 17 + 3; return 1; }
    if (x & 2) { *out = (U)x * 19 + 5; return 2; }
    if (x & 4) { *out = (U)x * 23 + 7; return 3; }
    if (x & 8) { *out = (U)x * 29 + 11; return 4; }
    if (x & 16) { *out = (U)x * 31 + 13; return 5; }
    if (x & 32) { *out = (U)x * 37 + 17; return 6; }
    *out = -(U)x;
    return 7;
}
U sum(const unsigned *p, unsigned n) {
    U acc = 0;
    for (unsigned i = 0; i < n; ++i) {
        long v;
        classify(p+i, (U *)&v);
        acc = (U)v + acc * 7;
    }
    return acc;
}
"""

DRIVER = r"""
#include <stdio.h>
extern unsigned long sum(const unsigned *, unsigned);
int main(void) {
    unsigned v[4096], x = 7;
    for (unsigned i = 0; i < 4096; i++) v[i] = x = x * 1664525u + 1013904223u;
    for (unsigned n = 0; n <= 4096; n += 16) printf("%lu\n", sum(v, n));
}
"""


def check(root, cc, host, name, source, expect=False, flags=(), policy="1"):
    src = root / "case.c"
    src.write_text(source)
    env = dict(os.environ, AIR_OUTPUT_INLINE_TRACE="1")
    if policy is not None:
        env["AIR_C23_OUTPUT_INLINE"] = policy
    else:
        env.pop("AIR_C23_OUTPUT_INLINE", None)
    cmd = [cc, "-O2", "-std=gnu11", *flags, "-c", src, "-o", root / "air.o"]
    result = sp.run(cmd, check=True, env=env, capture_output=True, text=True)
    hit = "AIR_OUTPUT_INLINE sum -> classify " in result.stderr
    assert hit == expect, (name, result.stderr)
    if expect:
        asm = sp.check_output(["objdump", "-dr", "--disassemble=sum", root / "air.o"])
        assert b"classify" not in asm, (name, asm)
    for tag, unit in (("air", root / "air.o"), ("host", src)):
        sp.run([host, "-O2", "-std=gnu11", root / "driver.c", unit, "-o", root / tag],
               check=True)
    assert sp.check_output([root / "air"]) == sp.check_output([root / "host"]), name
    print(name, "ok")


def main():
    cc, host = sys.argv[1:]
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "driver.c").write_text(DRIVER)

        def case(name, text=SOURCE, expect=False, flags=()):
            check(root, cc, host, name, text, expect, flags)

        case("local", expect=True)
        case("same signedness", SOURCE.replace("long v;", "U v;"), True)
        check(root, cc, host, "O3 default", SOURCE, True, ("-O3",), None)
        check(root, cc, host, "O3 explicit veto", SOURCE, False, ("-O3",), "0")
        check(root, cc, host, "O2 default", SOURCE, False, (), None)
        # The input may alias the output. Read before the store on every arm.
        alias = SOURCE.replace("const unsigned *p, U *out", "const U *p, U *out")
        alias = alias.replace("long v;", "U v = p[i];").replace("classify(p+i,", "classify(&v,")
        case("aliased arguments", alias, True)
        case("volatile", SOURCE.replace("const unsigned *p, U *out", "const volatile unsigned *p, U *out"))
        case("atomic", SOURCE.replace("x = *p", "x = __atomic_load_n(p, __ATOMIC_RELAXED)"))
        case("asm", SOURCE.replace("unsigned x =", 'asm volatile ("" ::: "memory"); unsigned x ='))
        case("address escapes", SOURCE.replace("U sum(", "unsigned (*volatile ref)(const unsigned *, U *) = classify;\nU sum("))
        case("extra store", SOURCE.replace("unsigned x =", "*out = 99; unsigned x ="))
        for attr in ("noinline", "noipa", "ms_abi"):
            case(attr, SOURCE.replace("static unsigned", f"static __attribute__(({attr})) unsigned"))
        case("debug", flags=("-g",))
        case("unwind", flags=("-fasynchronous-unwind-tables",))
        case("O0", flags=("-O0",))

        # Cloning the full ladder is expensive. Only two callers per TU.
        leaf, loop = SOURCE.split("U sum(")
        many = leaf + "".join(f"U sum{i}(" + loop for i in range(5))
        src = root / "many.c"
        src.write_text(many)
        result = sp.run([cc, "-O2", "-std=gnu11", "-c", src, "-o", root / "many.o"],
                        check=True, env=dict(os.environ, AIR_OUTPUT_INLINE_TRACE="1", AIR_C23_OUTPUT_INLINE="1"),
                        capture_output=True, text=True)
        assert result.stderr.count(" -> classify ") == 2, result.stderr
        print("TU budget ok")


if __name__ == "__main__":
    main()
