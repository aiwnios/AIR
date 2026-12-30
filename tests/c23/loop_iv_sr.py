#!/usr/bin/env python3
"""End-to-end C23 test for target-independent IV Strength Reduction."""
import os
import pathlib
import subprocess as sp
import sys
import tempfile


UNIT_C = r"""
#include <stddef.h>
#include <stdint.h>

/* stb-style shifted affine index: (k + coeff_group - n0) * 4 */
int64_t stb_shifted(const int32_t *src, int64_t n, int64_t coeff_group, int64_t n0) {
  int64_t sum = 0;
  for (int64_t k = 0; k < n; k++) {
    sum += src[k + coeff_group - n0];
  }
  return sum;
}

/* Non-power-of-two stride (struct of 3 int32s = 12 bytes) with sibling offsets. */
typedef struct { int32_t a, b, c; } Triple;
int64_t sum_triples(const Triple *p, int64_t n) {
  int64_t acc = 0;
  for (int64_t i = 0; i < n; i++) {
    acc += (int64_t)p[i].a + (int64_t)p[i].b * 2 + (int64_t)p[i].c * 3;
  }
  return acc;
}
"""

DRIVER_C = r"""
#include <stdint.h>
#include <stdio.h>

typedef struct { int32_t a, b, c; } Triple;
extern int64_t stb_shifted(const int32_t *src, int64_t n, int64_t coeff_group, int64_t n0);
extern int64_t sum_triples(const Triple *p, int64_t n);

int main(void) {
  int32_t buf[64];
  for (int i = 0; i < 64; i++) buf[i] = i * 13 - 200;
  for (int64_t n = 0; n <= 20; n++) {
    int64_t cg = 17, n0 = 6;
    int64_t want = 0;
    for (int64_t k = 0; k < n; k++) want += buf[k + cg - n0];
    int64_t got = stb_shifted(buf, n, cg, n0);
    if (got != want) {
      fprintf(stderr, "stb_shifted mismatch n=%lld got=%lld want=%lld\n",
              (long long)n, (long long)got, (long long)want);
      return 1;
    }
  }
  Triple ts[32];
  for (int i = 0; i < 32; i++) {
    ts[i].a = i * 5 - 30;
    ts[i].b = i * 3 + 7;
    ts[i].c = -i * 2 + 11;
  }
  for (int64_t n = 0; n <= 32; n++) {
    int64_t want = 0;
    for (int64_t i = 0; i < n; i++)
      want += (int64_t)ts[i].a + (int64_t)ts[i].b * 2 + (int64_t)ts[i].c * 3;
    int64_t got = sum_triples(ts, n);
    if (got != want) {
      fprintf(stderr, "sum_triples mismatch n=%lld got=%lld want=%lld\n",
              (long long)n, (long long)got, (long long)want);
      return 2;
    }
  }
  return 0;
}
"""


def run(*args, cwd, env=None):
  return sp.run(args, cwd=cwd, env=env, text=True, capture_output=True, timeout=60, check=True)


def main():
  if len(sys.argv) < 2:
    print("usage: loop_iv_sr.py <aircc> [gcc]", file=sys.stderr)
    return 2
  aircc = str(pathlib.Path(sys.argv[1]).resolve())
  gcc = sys.argv[2] if len(sys.argv) > 2 else "gcc"
  with tempfile.TemporaryDirectory(prefix="air-iv-sr-") as td:
    d = pathlib.Path(td)
    (d / "unit.c").write_text(UNIT_C)
    (d / "driver.c").write_text(DRIVER_C)
    run(gcc, "-O2", "unit.c", "driver.c", "-o", "oracle", cwd=d)
    run(d / "oracle", cwd=d)

    env_trace = dict(os.environ)
    env_trace["AIR_IV_SR_TRACE"] = "1"
    env_off = dict(os.environ)
    env_off["AIR_NO_IV_SR"] = "1"

    for tier in ("-O2", "-O3"):
      res = run(aircc, tier, "-c", "unit.c", "-o", "unit.o", cwd=d, env=env_trace)
      assert "iv-sr " in res.stderr, f"expected IV-SR to fire at {tier}, stderr={res.stderr!r}"
      run(gcc, "-O2", "driver.c", "unit.o", "-o", "verify", cwd=d)
      run(d / "verify", cwd=d)

      # Also verify AIR_NO_IV_SR=1 produces identical runtime results.
      run(aircc, tier, "-c", "unit.c", "-o", "unit_off.o", cwd=d, env=env_off)
      run(gcc, "-O2", "driver.c", "unit_off.o", "-o", "verify_off", cwd=d)
      run(d / "verify_off", cwd=d)

  print("loop_iv_sr: C23 O2/O3 IV-SR trace + runtime parity passed")
  return 0


if __name__ == "__main__":
  sys.exit(main())
