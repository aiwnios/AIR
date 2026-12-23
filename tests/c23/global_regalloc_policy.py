"""Global register-allocator policy: -O3 default, explicit overrides, execution.

-O2 and below must keep the classic allocator byte-for-byte, -O3 must select
the global path, an explicit flag must win over the level, and the resulting
binary must still run correctly.
"""
import subprocess as sp
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

cc = sys.argv[1]

SOURCE = r"""
#include <stdio.h>
#include <stdint.h>
static uint64_t mix(uint64_t n) {
  uint64_t a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, h = 8;
  for (uint64_t i = 0; i < n; i++) {
    a = a * 3 + b; b = b ^ (a >> 1); c += a * b; d ^= c + i;
    e = e * 5 + d; f ^= e >> 2; g += f ^ b; h = h * 7 + g;
    if (a & 1) { a += h; b ^= g; } else { c -= f; d += e; }
  }
  return a ^ b ^ c ^ d ^ e ^ f ^ g ^ h;
}
int main(void) { printf("%llu\n", (unsigned long long)mix(64)); return 0; }
"""


def run(*args, **kw):
    return sp.run(list(args), check=False, **kw)


with TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    src = tmp / "policy.c"
    src.write_text(SOURCE)

    def obj(*flags):
        out = tmp / ("o" + str(len(list(tmp.iterdir()))) + ".o")
        r = run(cc, "-std=gnu11", *flags, "-c", src, "-o", out,
                capture_output=True, text=True)
        assert r.returncode == 0, (flags, r.stderr[-2000:])
        return out.read_bytes()

    o2 = obj("-O2")
    o2_off = obj("-O2", "--no-air-global-regalloc")
    o2_on = obj("-O2", "--air-global-regalloc")
    o3 = obj("-O3")
    o3_on = obj("-O3", "--air-global-regalloc")
    o3_off = obj("-O3", "--no-air-global-regalloc")

    # O2 and below: classic allocator, unchanged by the flag plumbing.
    assert o2 == o2_off, "-O2 default is not the classic allocator"
    # O3: global allocator by default; the explicit flags agree.
    assert o3 == o3_on, "-O3 default is not --air-global-regalloc"
    assert o3 != o3_off, "-O3 global allocator declined on the policy fixture"
    # The opt-in still works below O3 and changes the allocation.
    assert o2_on != o2, "--air-global-regalloc had no effect at -O2"
    assert o2_on != o2_off

    # Every mode must produce a correct executable with the same output.
    expected = None
    for flags in (("-O2",), ("-O2", "--air-global-regalloc"), ("-O3",),
                  ("-O3", "--no-air-global-regalloc")):
        exe = tmp / "fixture"
        r = run(cc, "-std=gnu11", *flags, src, "-o", exe,
                capture_output=True, text=True)
        assert r.returncode == 0, (flags, r.stderr[-2000:])
        got = sp.check_output([str(exe)], text=True)
        if expected is None:
            expected = got
        assert got == expected, (flags, got, expected)

print("global-regalloc policy: O2 classic, O3 global, explicit overrides, execution OK")
