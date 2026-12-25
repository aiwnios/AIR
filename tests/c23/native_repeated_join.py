#!/usr/bin/env python3
"""An ordinary C23 two-input join with a physical fallthrough bridge."""

import os
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path


SOURCE = """
unsigned long NAME(unsigned sel, unsigned long a, unsigned long b) {
  unsigned long x;
  if (sel) { x = a; goto test_a; }
  x = b; goto test_b;
test_a:
  if (x < 9) goto join;
  return 49153;
test_b:
  if (x >= 9) return 49154;
  goto bridge1;
bridge1:
  goto bridge2;
bridge2:
  goto join;
join:
  RESULT
}
"""
DRIVER = """
unsigned long bridged(unsigned sel, unsigned long a, unsigned long b);
unsigned long folded(unsigned sel, unsigned long a, unsigned long b);
unsigned long changed(unsigned sel, unsigned long a, unsigned long b);
int main(void) {
  static const unsigned long v[] = {0, 1, 7, 8, 9, 10, 1UL << 63, ~0UL};
  for (unsigned s = 0; s < 2; s++)
    for (unsigned i = 0; i < sizeof v / sizeof *v; i++)
      for (unsigned j = 0; j < sizeof v / sizeof *v; j++) {
        unsigned long x = s ? v[i] : v[j];
        unsigned long expected = x < 9 ? x : (s ? 49153 : 49154);
        if (bridged(s, v[i], v[j]) != expected) return 1;
        if (folded(s, v[i], v[j]) != expected) return 2;
        if (!s && x < 9) {
          x ^= 8;
          expected = x < 9 ? x : 49155;
        }
        if (changed(s, v[i], v[j]) != expected) return 3;
      }
  return 0;
}
"""


def main():
    objdump = shutil.which("objdump")
    if not objdump or sys.platform != "linux" or platform.machine() not in ("x86_64", "amd64"):
        return 77
    aircc = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="air-c23-repeated-join-") as work:
        root = Path(work)
        (root / "probe.c").write_text(
            SOURCE.replace("NAME", "bridged").replace("RESULT", "if (x < 9) return x; return 49155;")
            + SOURCE.replace("NAME", "folded").replace("RESULT", "return x;")
            # An intervening write invalidates an otherwise-identical predicate.
            + SOURCE.replace("NAME", "changed").replace("bridge2:", "bridge2: x ^= 8;")
                    .replace("RESULT", "if (x < 9) return x; return 49155;")
        )
        (root / "driver.c").write_text(DRIVER)
        env = dict(os.environ, AIRCC_CLANG="/no/external/clang")
        flags = [aircc, "-O2", "-std=c23", "-ffreestanding"]
        sp.run(flags + ["-c", "probe.c", "-o", "probe.o"], cwd=root, env=env, check=True)
        sp.run(flags + ["driver.c", "probe.o", "-o", "probe"], cwd=root, env=env, check=True)
        sp.run([str(root / "probe")], cwd=root, check=True)
        disassembly = sp.check_output([objdump, "-d", "-M", "att", "probe.o"], cwd=root, text=True)
        counts = {}
        current = None
        for line in disassembly.splitlines():
            label = re.match(r"^[0-9a-f]+ <([^>]+)>:$", line)
            if label:
                current = label.group(1)
                counts[current] = 0
            elif current and re.search(r"\bcmpq?\s+\$0x9,", line):
                counts[current] += 1
        # Keep both initial compares, but eliminate the third one at the
        # join: the manually folded control has exactly two on the baseline.
        assert (counts.get("bridged"), counts.get("folded")) == (2, 2), counts
        print("native C23 repeated join: 2 compares in pure join/control; "
              "128 execution cases per variant including a writing bridge")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
