"""Cross-block promotion across calls and a real SysV aggregate return."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile

if sys.platform != "linux" or platform.machine() != "x86_64" or not shutil.which("gcc"):
    sys.exit(77)

cc = str(Path(sys.argv[1]).resolve())
body = "\n".join(f"if ((x ^ y) & {1 << (i % 31)}ul) x += y ^ {i + 1}ul;"
                 for i in range(560))
unit = """
typedef unsigned long U;
typedef struct { U a; double b; } Pair;
extern Pair step(U *, U, double);
U test(U x, U y) {
    U escaped = 123, a = x, b = y;
    for (U j=0; j<(y & 7); ++j) {
        U tmp = a; a = b; b = tmp;
        Pair p = step(&escaped, a, (double)j);
        x += p.a + (U)p.b;
    }
""" + body + """
    return x ^ escaped ^ (a+3*b);
}
"""
driver = """
#include <stdio.h>
typedef unsigned long U;
typedef struct { U a; double b; } Pair;
extern U test(U,U);
Pair step(U *p, U a, double b) {
    *p += a;
    return (Pair){*p ^ 413, b+12.0};
}
int main(void) {
    U r=1;
    for (U j=0;j<1000;++j) r=test(r,j+1);
    printf("%lu\\n", r);
}
"""
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    (root / "unit.c").write_text(unit)
    (root / "driver.c").write_text(driver)

    def run(*cmd, **kwargs):
        return subprocess.run(cmd, check=True, cwd=root, stdout=subprocess.PIPE,
                              timeout=60, **kwargs).stdout

    run("gcc", "-O2", "unit.c", "driver.c", "-o", "ref")
    expected = run("./ref")
    for level in ("-O2", "-O3"):
        for mode in ("0", "1"):
            env = dict(os.environ, AIR_CROSS_SSA_TRACE="1")
            flags = ["--air-cross-ssa", "--air-cross-alloc" if mode == "1" else "--no-air-cross-alloc"]
            proc = subprocess.run([cc, level, *flags, "--air-dom-gvn", "--air-simple-pre", "-c",
                                   "unit.c", "-o", "unit.o"], cwd=root, env=env,
                                  stderr=subprocess.PIPE, timeout=60, text=True)
            if proc.returncode or not re.search(r"cross test applied=1 locals=[1-9]\d* phis=[1-9]", proc.stderr):
                sys.exit(proc.stderr or "cross SSA did not run")
            if mode == "1":
                assert re.search(r"cross-alloc test allocated=1 .*residents=[1-9]", proc.stderr), proc.stderr
            run("gcc", "-no-pie", "unit.o", "driver.c", "-o", "test")
            assert run("./test") == expected, (level, mode)

    # A volatile access or indirect terminator excludes the entire function.
    for prefix in ("volatile U z=x; x=z;", "void *p=&&L; goto *p; L: ;"):
        (root / "guard.c").write_text("typedef unsigned long U; U guard(U x,U y){" +
                                      prefix + body + "return x;}")
        for mode in ("0", "1"):
            flags = ["--air-cross-ssa", "--air-cross-alloc"] if mode == "1" else ["--no-air-cross-ssa", "--no-air-cross-alloc"]
            run(cc, "-O2", "-std=gnu11", *flags, "-c", "guard.c", "-o", mode+".o")
        assert (root / "0.o").read_bytes() == (root / "1.o").read_bytes()
