#!/usr/bin/env python3
"""End-to-end C23 differential tests for the VPlan-lite counted-loop vectorizer.

Compiles mixed-width widening/narrowing maps, multi-statement/multi-store
bodies, 1- and 2-sided conditional stores via if-conversion (including the
LZ4_renormDictT unsigned pattern), multi-loop code-size budgets, and
constant-trip-count cost-model decisions with GCC, AIRcc --no-air-loop-vectorize,
and AIRcc -O2 (default). Every arm must produce GCC's exact output, and the
vectorized arm must emit vectorized code for the expected loops.
"""
import os
import pathlib
import subprocess as sp
import sys
import tempfile

SRC = r"""
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct { uint32_t hashTable[256]; uint32_t extra; } Dict;

__attribute__((noinline))
static void renorm_u32(Dict *d, uint32_t delta) {
  for (int i = 0; i < (1 << (10 - 2)); i++) {
    if (d->hashTable[i] < delta) d->hashTable[i] = 0;
    else d->hashTable[i] -= delta;
  }
}

__attribute__((noinline))
static void cond_store_1side_u16(uint16_t *a, const uint16_t *b, uint16_t k, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (b[i] > k) a[i] = b[i];
  }
}

__attribute__((noinline))
static void widen_u8_u32(uint32_t *dst, const uint8_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = (uint32_t)src[i] + 7u;
}

__attribute__((noinline))
static void widen_s8_s32(int32_t *dst, const int8_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = (int32_t)src[i] - 3;
}

__attribute__((noinline))
static void narrow_u32_u8(uint8_t *dst, const uint32_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = (uint8_t)((src[i] >> 4) + 1u);
}

__attribute__((noinline))
static void multi_stmt(uint32_t *a, uint32_t *b, const uint32_t *x, const uint32_t *y, size_t n) {
  for (size_t i = 0; i < n; i++) {
    uint32_t t = x[i] + y[i];
    a[i] = t ^ 0x55aa55aau;
    b[i] = x[i] - y[i];
  }
}

__attribute__((noinline))
static void chacha_add16(uint32_t *out, const uint32_t *x, const uint32_t *in) {
  for (int i = 0; i < 16; i++) out[i] = x[i] + in[i];
}

__attribute__((noinline))
static void two_fills_inclusive(uint16_t *a, uint16_t *b) {
  for (int i = 0; i <= 15; i++) a[i] = 0;
  for (int i = 0; i <= 31; i++) b[i] = 0x1234;
}

static uint64_t hash_bytes(const void *p, size_t n) {
  const uint8_t *b = (const uint8_t *)p;
  uint64_t h = 0xcbf29ce484222325ULL;
  for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ULL;
  return h;
}

int main(void) {
  uint64_t out = 0;
  Dict d;
  for (int i = 0; i < 256; i++) d.hashTable[i] = (uint32_t)(i * 17u + (i & 1 ? 0x80000000u : 0u));
  renorm_u32(&d, 2000u);
  out ^= hash_bytes(d.hashTable, sizeof d.hashTable);

  uint16_t a16[73], b16[73];
  for (size_t i = 0; i < 73; i++) { a16[i] = (uint16_t)(i * 3u); b16[i] = (uint16_t)(i * 1111u); }
  cond_store_1side_u16(a16, b16, 20000u, 73);
  out ^= hash_bytes(a16, sizeof a16);
  /* Overlap fallback check */
  cond_store_1side_u16(b16 + 1, b16, 15000u, 70);
  out ^= hash_bytes(b16, sizeof b16);

  uint8_t s8[73], d8[73];
  int8_t ss8[73];
  uint32_t d32[73], x32[73], y32[73], a32[73], b32[73];
  int32_t sd32[73];
  for (size_t i = 0; i < 73; i++) {
    s8[i] = (uint8_t)(i * 7u + 13u);
    ss8[i] = (int8_t)((int)i * 5 - 120);
    x32[i] = (uint32_t)(i * 2654435761u);
    y32[i] = (uint32_t)(i * 1013904223u + 17u);
  }
  widen_u8_u32(d32, s8, 73);
  widen_s8_s32(sd32, ss8, 73);
  narrow_u32_u8(d8, x32, 73);
  multi_stmt(a32, b32, x32, y32, 73);
  out ^= hash_bytes(d32, sizeof d32);
  out ^= hash_bytes(sd32, sizeof sd32);
  out ^= hash_bytes(d8, sizeof d8);
  out ^= hash_bytes(a32, sizeof a32);
  out ^= hash_bytes(b32, sizeof b32);
  /* Multi-store write-write overlap fallback check */
  multi_stmt(a32, a32 + 1, x32, y32, 70);
  out ^= hash_bytes(a32, sizeof a32);

  uint32_t c16[16];
  chacha_add16(c16, x32, y32);
  out ^= hash_bytes(c16, sizeof c16);

  uint16_t f1[16], f2[32];
  memset(f1, 0xff, sizeof f1);
  memset(f2, 0xff, sizeof f2);
  two_fills_inclusive(f1, f2);
  out ^= hash_bytes(f1, sizeof f1);
  out ^= hash_bytes(f2, sizeof f2);

  printf("%016llx\n", (unsigned long long)out);
  return 0;
}
"""


def run(cmd, cwd, env=None):
    return sp.run(cmd, cwd=cwd, env=env, capture_output=True, text=True)


def main():
    if len(sys.argv) < 2:
        print("usage: vplan_vectorize.py <aircc> [gcc]", file=sys.stderr)
        return 2
    aircc = str(pathlib.Path(sys.argv[1]).resolve())
    gcc = sys.argv[2] if len(sys.argv) > 2 else "gcc"
    with tempfile.TemporaryDirectory(prefix="vplan-vec-") as td:
        d = pathlib.Path(td)
        src = d / "vplan.c"
        src.write_text(SRC)
        outs = {}
        trace_lines = []
        for tag, cc, extra_env in (
            ("gcc", [gcc, "-O2"], None),
            ("novec", [aircc, "-O2", "--no-air-loop-vectorize"], None),
            ("vplan", [aircc, "-O2"], dict(os.environ, AIR_CV_TRACE="1")),
        ):
            exe = d / f"vplan-{tag}"
            r = run([*cc, str(src), "-o", str(exe)], d, env=extra_env)
            if r.returncode != 0:
                print(f"vplan_vectorize: compile failed ({tag}): {r.stderr}", file=sys.stderr)
                return 1
            if tag == "vplan":
                trace_lines = [ln for ln in r.stderr.splitlines() if ln.startswith("AIR_CV_VEC ")]
            r = run([str(exe)], d)
            if r.returncode != 0:
                print(f"vplan_vectorize: run failed ({tag}): rc={r.returncode}", file=sys.stderr)
                return 1
            outs[tag] = r.stdout.strip()
        if outs["novec"] != outs["gcc"] or outs["vplan"] != outs["gcc"]:
            print(f"vplan_vectorize: mismatch gcc={outs['gcc']} novec={outs['novec']} vplan={outs['vplan']}",
                  file=sys.stderr)
            return 1
        # Expect all 9 loops in the 8 helper functions to vectorize.
        if len(trace_lines) < 9:
            print(f"vplan_vectorize: expected >=9 vectorized loops, got {len(trace_lines)}:\n" +
                  "\n".join(trace_lines), file=sys.stderr)
            return 1
    print(f"vplan_vectorize: ok ({len(trace_lines)} loops vectorized, output={outs['vplan']})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
