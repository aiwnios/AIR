"""Form a single-use address in its SysV argument register, even across a call."""
import os
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
    sys.exit(77)
cc, host = sys.argv[1:]
source = r"""
extern int logfn(void *, const char *, ...);
extern long query(void);
extern long check(long *, const char *, long, long, long, long, long);
extern long init(long *, long);
extern long pair(long *, long *);

int log_value(void *p, long x) { return logfn(p, "value %ld", x); }
long pressure(long x) {
    long a = 4;
    long r = check(&a, "foo", query(), x, x+2, x+3, x+4);
    return r + a;
}
long frame(void) { long a; return 3 + init(&a, query()); }
long twice(void) { long a; return 3 + pair(&a, &a); }
"""
harness = r"""
#include <stdarg.h>
#include <string.h>
extern int log_value(void *, long);
extern long pressure(long), frame(void), twice(void);
static long expect;
int logfn(void *p, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    long x = va_arg(ap, long);
    va_end(ap);
    return p == &expect && !strcmp(fmt, "value %ld") && x == expect;
}
long query(void) { return 73; }
long check(long *p, const char *s, long q, long x, long y, long z, long w) {
    if (*p != 4 || strcmp(s, "foo") || q != 73 || x != expect ||
        y != x+2 || z != x+3 || w != x+4) return -1;
    *p = 10;
    return 32;
}
long init(long *p, long q) { *p = 39; return q == 73 ? *p : 0; }
long pair(long *p, long *q) { *p = 39; return p == q ? *q : 0; }
int main(void) {
    for (expect = -128; expect <= 128; ++expect)
        if (!log_value(&expect, expect) || pressure(expect) != 42) return 1;
    return frame() != 42 || twice() != 42;
}
"""
with tempfile.TemporaryDirectory() as td:
    path = Path(td)
    c, h, asm, obj, exe = (path / x for x in ("test.c", "host.c", "test.s", "test.o", "app"))
    c.write_text(source)
    h.write_text(harness)
    env = dict(os.environ, AIR_ALLOC_VERIFY="1")

    def run(*flags):
        cmd = [cc, "-O3", *flags, c]
        sp.run([*cmd, "-fverbose-asm", "--air-opt-stats", "-S", "-o", asm], env=env, check=True)
        stats = {name: (int(slots), int(remats)) for name, slots, remats in re.findall(
            r"AIR x64 (\w+): spill_slots=(\d+) remat_values=(\d+)", asm.read_text())}
        sp.run([*cmd, "-c", "-o", obj], env=env, check=True)
        sp.run([host, "-no-pie", h, obj, "-o", exe], check=True)
        sp.run([exe], check=True)
        return stats

    on = run()
    off = run("--no-air-remat")
    assert on["pressure"][0] < off["pressure"][0], (on, off)
    assert on["twice"][1] == 0, on
    assert on["log_value"] == off["log_value"] == (0, 0), (on, off)
    assert on["frame"] == (0, 1) and off["frame"] == (1, 0), (on, off)
    for option in ("-g", "-fasynchronous-unwind-tables", "--no-air-global-regalloc"):
        control = run(option)
        assert control["log_value"][1] == control["frame"][1] == 0, control
