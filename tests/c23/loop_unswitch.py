#!/usr/bin/env python3
"""End-to-end C23 test for target-independent Loop Unswitching."""
import os
import pathlib
import subprocess as sp
import sys
import tempfile


UNIT_C = r"""
#include <stdint.h>

/* QOI-style inner pixel loop with invariant `channels == 4` check. */
uint64_t qoi_pack_pixels(uint8_t *dst, const uint8_t *src, int64_t npixels, int channels) {
  uint64_t hash = 0;
  int64_t out = 0;
  for (int64_t i = 0; i < npixels; i++) {
    uint8_t r = src[i * 4 + 0];
    uint8_t g = src[i * 4 + 1];
    uint8_t b = src[i * 4 + 2];
    dst[out++] = r;
    dst[out++] = g;
    dst[out++] = b;
    if (channels == 4) {
      uint8_t a = src[i * 4 + 3];
      dst[out++] = a;
      hash += (uint64_t)a * 11u;
    } else {
      hash += (uint64_t)r + (uint64_t)g;
    }
  }
  return hash + (uint64_t)out;
}

/* Mode-switched store loop (stores prevent if-conversion, so unswitching hoists `mode == 1`). */
int64_t mode_store(int32_t *dst, const int32_t *xs, int64_t n, int mode) {
  int64_t acc = 0;
  for (int64_t i = 0; i < n; i++) {
    int32_t v = xs[i];
    if (mode == 1) {
      dst[i] = v * 3 + 1;
      acc += (int64_t)v * 3 + 1;
    } else {
      dst[i] = v - 2;
      acc += (int64_t)v - 2;
    }
  }
  return acc;
}
"""

DRIVER_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern uint64_t qoi_pack_pixels(uint8_t *dst, const uint8_t *src, int64_t npixels, int channels);
extern int64_t mode_store(int32_t *dst, const int32_t *xs, int64_t n, int mode);

static uint64_t ref_qoi(uint8_t *dst, const uint8_t *src, int64_t npixels, int channels) {
  uint64_t hash = 0;
  int64_t out = 0;
  for (int64_t i = 0; i < npixels; i++) {
    uint8_t r = src[i * 4 + 0];
    uint8_t g = src[i * 4 + 1];
    uint8_t b = src[i * 4 + 2];
    dst[out++] = r;
    dst[out++] = g;
    dst[out++] = b;
    if (channels == 4) {
      uint8_t a = src[i * 4 + 3];
      dst[out++] = a;
      hash += (uint64_t)a * 11u;
    } else {
      hash += (uint64_t)r + (uint64_t)g;
    }
  }
  return hash + (uint64_t)out;
}

int main(void) {
  uint8_t src[128], dst_got[128], dst_want[128];
  for (int i = 0; i < 128; i++) src[i] = (uint8_t)(i * 37 + 13);
  for (int ch = 3; ch <= 4; ch++) {
    for (int64_t n = 0; n <= 32; n++) {
      memset(dst_got, 0xA5, sizeof dst_got);
      memset(dst_want, 0xA5, sizeof dst_want);
      uint64_t got = qoi_pack_pixels(dst_got, src, n, ch);
      uint64_t want = ref_qoi(dst_want, src, n, ch);
      if (got != want || memcmp(dst_got, dst_want, sizeof dst_got) != 0) {
        fprintf(stderr, "qoi mismatch ch=%d n=%lld got=%llu want=%llu\n",
                ch, (long long)n, (unsigned long long)got, (unsigned long long)want);
        return 1;
      }
    }
  }

  int32_t xs[32], out_got[32], out_want[32];
  for (int i = 0; i < 32; i++) xs[i] = i * 11 - 100;
  for (int mode = 0; mode <= 2; mode++) {
    for (int64_t n = 0; n <= 32; n++) {
      memset(out_got, 0x5A, sizeof out_got);
      memset(out_want, 0x5A, sizeof out_want);
      int64_t want = 0;
      for (int64_t i = 0; i < n; i++) {
        if (mode == 1) {
          out_want[i] = xs[i] * 3 + 1;
          want += (int64_t)xs[i] * 3 + 1;
        } else {
          out_want[i] = xs[i] - 2;
          want += (int64_t)xs[i] - 2;
        }
      }
      int64_t got = mode_store(out_got, xs, n, mode);
      if (got != want || memcmp(out_got, out_want, sizeof out_got) != 0) {
        fprintf(stderr, "mode_store mismatch mode=%d n=%lld got=%lld want=%lld\n",
                mode, (long long)n, (long long)got, (long long)want);
        return 2;
      }
    }
  }
  return 0;
}
"""


def run(*args, cwd, env=None):
  return sp.run(args, cwd=cwd, env=env, text=True, capture_output=True, timeout=60, check=True)


def main():
  if len(sys.argv) < 2:
    print("usage: loop_unswitch.py <aircc> [gcc]", file=sys.stderr)
    return 2
  aircc = str(pathlib.Path(sys.argv[1]).resolve())
  gcc = sys.argv[2] if len(sys.argv) > 2 else "gcc"
  with tempfile.TemporaryDirectory(prefix="air-loop-unswitch-") as td:
    d = pathlib.Path(td)
    (d / "unit.c").write_text(UNIT_C)
    (d / "driver.c").write_text(DRIVER_C)
    run(gcc, "-O2", "unit.c", "driver.c", "-o", "oracle", cwd=d)
    run(d / "oracle", cwd=d)

    env_trace = dict(os.environ)
    env_trace["AIR_LOOP_UNSWITCH_TRACE"] = "1"
    env_off = dict(os.environ)
    env_off["AIR_NO_LOOP_UNSWITCH"] = "1"

    for tier in ("-O2", "-O3"):
      res = run(aircc, tier, "-c", "unit.c", "-o", "unit.o", cwd=d, env=env_trace)
      lines = [ln for ln in res.stderr.splitlines() if ln.startswith("loop-unswitch ")]
      assert len(lines) >= 2, (
          f"expected loop-unswitch to fire on both functions at {tier}, stderr={res.stderr!r}")
      run(gcc, "-O2", "driver.c", "unit.o", "-o", "verify", cwd=d)
      run(d / "verify", cwd=d)

      # Verify AIR_NO_LOOP_UNSWITCH=1 produces identical runtime results.
      run(aircc, tier, "-c", "unit.c", "-o", "unit_off.o", cwd=d, env=env_off)
      run(gcc, "-O2", "driver.c", "unit_off.o", "-o", "verify_off", cwd=d)
      run(d / "verify_off", cwd=d)

  print("loop_unswitch: C23 O2/O3 unswitch trace (2/2 fns) + runtime parity passed")
  return 0


if __name__ == "__main__":
  sys.exit(main())
