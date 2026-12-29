#!/usr/bin/env python3
"""GCC differential regtest + activation/codegen census for AIR_LOOP_FORWARD=1."""
import os
import pathlib
import platform
import re
import subprocess as sp
import sys
import tempfile

CASES = r"""
#include <stddef.h>
#include <stdint.h>

/* ---- Positive cases: forward, unit-stride integer recurrences ---- */
void prefix_u64(uint64_t *a, size_t n, uint64_t k) {
  for (size_t i = 0; i < n; i++)
    a[i + 1] = a[i] + k;
}

void delta_decode_i32(int32_t *a, const int32_t *d, size_t n) {
  for (size_t i = 0; i < n; i++)
    a[i + 1] = a[i] + d[i];
}

void delta_decode_i32_idx1(int32_t *a, const int32_t *d, int n) {
  for (int i = 1; i < n; i++)
    a[i] = a[i - 1] + d[i];
}

void delta_decode_i16(int16_t *a, const int16_t *d, size_t n) {
  for (size_t i = 0; i < n; i++)
    a[i + 1] = (int16_t)(a[i] + d[i]);
}

void delta_decode_u16(uint16_t *a, const uint16_t *d, size_t n) {
  for (size_t i = 0; i < n; i++)
    a[i + 1] = (uint16_t)(a[i] + d[i]);
}

void delta_decode_i8(int8_t *a, const int8_t *d, size_t n) {
  for (size_t i = 0; i < n; i++)
    a[i + 1] = (int8_t)(a[i] + d[i]);
}

void delta_decode_u8(uint8_t *a, const uint8_t *d, size_t n) {
  for (size_t i = 0; i < n; i++)
    a[i + 1] = (uint8_t)(a[i] + d[i]);
}

void ptr_step_i32(int32_t *p, size_t n, int32_t k) {
  for (size_t i = 0; i < n; i++) {
    p[1] = p[0] + k;
    p++;
  }
}

uint64_t prefix_xor_sum(uint64_t *a, size_t n, uint64_t k) {
  uint64_t acc = 0;
  for (size_t i = 0; i < n; i++) {
    uint64_t v = (a[i] ^ k) + i;
    a[i + 1] = v;
    acc += v;
  }
  return acc;
}

void cum_counts_u32(uint32_t *out, const uint32_t *in, size_t n) {
  for (size_t i = 1; i < n; i++)
    out[i] = out[i - 1] + in[i];
}

/* 8 is a byte displacement outside the scale, not eight elements. */
void outer_shift_direct(unsigned char *base, size_t n, uint64_t k) {
  for (size_t i = 0; i < n; ++i)
    ((uint64_t *)(void *)(base + ((i << 3) + 8)))[1] =
      *(uint64_t *)(void *)(base + ((i << 3) + 8)) + k;
}

/* ---- Negative controls: must NOT activate loop-forward ---- */
void neg_split_scaled(unsigned char *base, size_t n, uint64_t k) {
  for (size_t i = 0; i < n; ++i)
    *(uint64_t *)(void *)(base + ((i + 9) << 3)) =
      *(uint64_t *)(void *)(base + ((i << 3) + 8)) + k;
}
void neg_saved_iv(uint64_t *a, size_t n, uint64_t k) {
  for (size_t i = 0; i < n;) {
    uint64_t x = a[i] + k;
    a[i++] = x;
  }
}

void neg_volatile(volatile uint64_t *a, size_t n, uint64_t k) {
  for (size_t i = 0; i < n; i++)
    a[i + 1] = a[i] + k;
}

void neg_alias_write(uint64_t *a, uint64_t *b, size_t n, uint64_t k) {
  for (size_t i = 0; i < n; i++) {
    a[i + 1] = a[i] + k;
    b[i + 1] += 3;
  }
}

void neg_call(uint64_t *a, size_t n, void (*fn)(uint64_t *)) {
  for (size_t i = 0; i < n; i++) {
    a[i + 1] = a[i] + 1;
    fn(&a[i + 1]);
  }
}

void neg_stride2(uint64_t *a, size_t n, uint64_t k) {
  for (size_t i = 0; i < n; i += 2)
    a[i + 2] = a[i] + k;
}

void neg_branch(uint64_t *a, size_t n, uint64_t k) {
  for (size_t i = 0; i < n; i++) {
    if ((i & 1) == 0)
      a[i + 1] = a[i] + k;
    else
      a[i + 1] = a[i] ^ k;
  }
}

typedef union { uint32_t u32; uint16_t u16[2]; } U32U16;
void neg_mixed_width(U32U16 *a, size_t n) {
  for (size_t i = 0; i < n; i++)
    a[i + 1].u32 = (uint32_t)a[i].u16[0] + 5u;
}

void neg_i32_vs_i64_bound(int32_t *a, int64_t n, int32_t k) {
  for (int i = 0; i < n; i++)
    a[i + 1] = a[i] + k;
}
"""

ORACLE = r"""
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void prefix_u64(uint64_t *, size_t, uint64_t);
void delta_decode_i32(int32_t *, const int32_t *, size_t);
void delta_decode_i32_idx1(int32_t *, const int32_t *, int);
void delta_decode_i16(int16_t *, const int16_t *, size_t);
void delta_decode_u16(uint16_t *, const uint16_t *, size_t);
void delta_decode_i8(int8_t *, const int8_t *, size_t);
void delta_decode_u8(uint8_t *, const uint8_t *, size_t);
void ptr_step_i32(int32_t *, size_t, int32_t);
uint64_t prefix_xor_sum(uint64_t *, size_t, uint64_t);
void cum_counts_u32(uint32_t *, const uint32_t *, size_t);
void outer_shift_direct(unsigned char *, size_t, uint64_t);
void neg_split_scaled(unsigned char *, size_t, uint64_t);
void neg_saved_iv(uint64_t *, size_t, uint64_t);
void neg_volatile(volatile uint64_t *, size_t, uint64_t);
void neg_alias_write(uint64_t *, uint64_t *, size_t, uint64_t);
void neg_call(uint64_t *, size_t, void (*)(uint64_t *));
void neg_stride2(uint64_t *, size_t, uint64_t);
void neg_branch(uint64_t *, size_t, uint64_t);
typedef union { uint32_t u32; uint16_t u16[2]; } U32U16;
void neg_mixed_width(U32U16 *, size_t);
void neg_i32_vs_i64_bound(int32_t *, int64_t, int32_t);

static void perturb(uint64_t *p) { *p ^= 0x55aaULL; }

static uint64_t fnv(uint64_t h, const void *buf, size_t n) {
  const uint8_t *p = (const uint8_t *)buf;
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ULL;
  return h;
}

int main(void) {
  long pg = sysconf(_SC_PAGESIZE);
  uint8_t *g = mmap(NULL, (size_t)(2 * pg), PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (g == MAP_FAILED || mprotect(g + pg, (size_t)pg, PROT_NONE)) return 2;

  /* Zero-trip checks against PROT_NONE and NULL: zero speculative loads! */
  prefix_u64((uint64_t *)(g + pg), 0, 7);
  prefix_u64(NULL, 0, 7);
  delta_decode_i32((int32_t *)(g + pg), (const int32_t *)(g + pg), 0);
  delta_decode_i32_idx1((int32_t *)(g + pg), (const int32_t *)(g + pg), 0);
  delta_decode_i32_idx1((int32_t *)(g + pg), (const int32_t *)(g + pg), 1);
  delta_decode_i16((int16_t *)(g + pg), NULL, 0);
  delta_decode_i8((int8_t *)(g + pg), NULL, 0);
  ptr_step_i32((int32_t *)(g + pg), 0, 5);
  cum_counts_u32((uint32_t *)(g + pg), NULL, 1);

  uint64_t h = 14695981039346656037ULL;
  for (size_t n = 0; n <= 48; n++) {
    uint64_t a64[64];
    memset(a64, 0, sizeof a64);
    a64[0] = 0x1000000000000003ULL + n;
    prefix_u64(a64, n, 13ULL + n);
    h = fnv(h, a64, (n + 1) * sizeof(uint64_t));

    /* Test delta_decode_i32 with disjoint d and bounded self-aliasing d == a (no signed overflow). */
    int32_t a32[64], d32[64];
    for (size_t i = 0; i < 64; i++) { a32[i] = (int32_t)(i * 7 - 50); d32[i] = (int32_t)(i * 3 - 20); }
    delta_decode_i32(a32, d32, n);
    h = fnv(h, a32, (n + 1) * sizeof(int32_t));
    for (size_t i = 0; i < 64; i++) a32[i] = (int32_t)(i + 1);
    delta_decode_i32(a32, a32, n < 12 ? n : 12);
    h = fnv(h, a32, ((n < 12 ? n : 12) + 1) * sizeof(int32_t));

    for (size_t i = 0; i < 64; i++) a32[i] = (int32_t)(i * 11 - 100);
    delta_decode_i32_idx1(a32, d32, (int)(n + 1));
    h = fnv(h, a32, (n + 1) * sizeof(int32_t));

    int16_t a16[64], d16[64];
    uint16_t u16[64], du16[64];
    for (size_t i = 0; i < 64; i++) {
      a16[i] = (int16_t)(32750 - (int)i * 5); d16[i] = (int16_t)(17 + i);
      u16[i] = (uint16_t)(65520 - i * 3);     du16[i] = (uint16_t)(19 + i);
    }
    delta_decode_i16(a16, d16, n);
    delta_decode_u16(u16, du16, n);
    h = fnv(h, a16, (n + 1) * sizeof(int16_t));
    h = fnv(h, u16, (n + 1) * sizeof(uint16_t));

    int8_t a8[64], d8[64];
    uint8_t u8[64], du8[64];
    for (size_t i = 0; i < 64; i++) {
      a8[i] = (int8_t)(120 - (int)i); d8[i] = (int8_t)(13 + (int)i);
      u8[i] = (uint8_t)(248 - i);     du8[i] = (uint8_t)(11 + i);
    }
    delta_decode_i8(a8, d8, n);
    delta_decode_u8(u8, du8, n);
    h = fnv(h, a8, (n + 1) * sizeof(int8_t));
    h = fnv(h, u8, (n + 1) * sizeof(uint8_t));

    for (size_t i = 0; i < 64; i++) a32[i] = -30000 + (int32_t)i;
    ptr_step_i32(a32, n, 123456);
    h = fnv(h, a32, (n + 1) * sizeof(int32_t));

    a64[0] = 0xfeedfaceULL ^ n;
    uint64_t xs = prefix_xor_sum(a64, n, 0x9e3779b9ULL);
    h = fnv(h, &xs, sizeof xs);
    h = fnv(h, a64, (n + 1) * sizeof(uint64_t));

    uint32_t co[64], ci[64];
    for (size_t i = 0; i < 64; i++) { co[i] = 5u; ci[i] = (uint32_t)(i * 13u + 1u); }
    cum_counts_u32(co, ci, n + 1);
    h = fnv(h, co, (n + 1) * sizeof(uint32_t));

    for (unsigned kind = 0; kind < 3; ++kind) {
      for (unsigned j = 0; j < 64; ++j) a64[j] = 67u * j + 13u;
      if (!kind) outer_shift_direct((unsigned char *)a64,n,5);
      else if (kind == 1) neg_split_scaled((unsigned char *)a64,n,5);
      else neg_saved_iv(a64,n,5);
      h = fnv(h, a64, sizeof a64);
    }

    /* Negative controls */
    volatile uint64_t va[64];
    va[0] = 9;
    neg_volatile(va, n, 4);
    for (size_t i = 0; i <= n; i++) { uint64_t t = va[i]; h = fnv(h, &t, sizeof t); }

    for (size_t i = 0; i < 64; i++) a64[i] = i + 1;
    neg_alias_write(a64, a64, n, 5);
    h = fnv(h, a64, (n + 1) * sizeof(uint64_t));

    for (size_t i = 0; i < 64; i++) a64[i] = i + 2;
    neg_call(a64, n, perturb);
    h = fnv(h, a64, (n + 1) * sizeof(uint64_t));

    for (size_t i = 0; i < 64; i++) a64[i] = i + 3;
    neg_stride2(a64, n & ~1u, 9);
    h = fnv(h, a64, (n + 2) * sizeof(uint64_t));

    for (size_t i = 0; i < 64; i++) a64[i] = i + 4;
    neg_branch(a64, n, 11);
    h = fnv(h, a64, (n + 1) * sizeof(uint64_t));

    U32U16 mw[64];
    for (size_t i = 0; i < 64; i++) mw[i].u32 = 0x12340000u + (uint32_t)i;
    neg_mixed_width(mw, n);
    h = fnv(h, mw, (n + 1) * sizeof(U32U16));

    for (size_t i = 0; i < 64; i++) a32[i] = (int32_t)(i * 5 - 10);
    neg_i32_vs_i64_bound(a32, (int64_t)n, 7);
    h = fnv(h, a32, (n + 1) * sizeof(int32_t));
  }

  munmap(g, (size_t)(2 * pg));
  printf("%016llx\n", (unsigned long long)h);
  return 0;
}
"""


def main():
    if (platform.system(), platform.machine()) != ("Linux", "x86_64"):
        return 77
    aircc, host = sys.argv[1:]
    aircc = str(pathlib.Path(aircc).resolve())
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        src, oracle, obj, exe = (d / n for n in ("cases.c", "oracle.c", "cases.o", "app"))
        src.write_text(CASES)
        oracle.write_text(ORACLE)

        def run(cc, value=(), verify=False, tier="-O3", poison=False):
            env = dict(os.environ, AIR_LOOP_FORWARD_TRACE="1")
            for key in ("AIR_CROSS_SSA","AIR_CROSS_SSA_ALLOC","AIR_CROSS_SSA_SIMD","AIR_LOOP_FORWARD"):
                env.pop(key, None)
            if verify:
                env["AIR_ALLOC_VERIFY"] = "1"
            if poison:
                env["AIR_LOOP_FORWARD"] = "1"
            args = [] if cc == host else ["--no-air-cross-simd"]
            cp = sp.run([cc, tier, "-fno-asynchronous-unwind-tables", *args, *value, "-c", src, "-o", obj],
                        env=env, capture_output=True, check=True, text=True)
            sp.run([host, "-O2", obj, oracle, "-o", exe], check=True)
            return obj.read_bytes(), sp.check_output([exe], text=True).strip(), cp.stderr

        ref_out = run(host)[1]
        unset_b, unset_out, unset_err = run(aircc)
        off_b, off_out, off_err = run(aircc, ("--no-air-loop-forward",))
        on_b, on_out, on_err = run(aircc, ("--air-loop-forward",), verify=True)

        assert unset_b == off_b, "default-off object bytes must match typed disable"
        assert on_b != off_b, "explicit loop forwarding must change generated code"
        assert unset_out == off_out == on_out == ref_out, (
            f"output mismatch: ref={ref_out} off={off_out} on={on_out}")
        assert "loop-forward" not in unset_err + off_err
        assert run(aircc, poison=True)[0] == off_b
        assert run(aircc, ("--air-loop-forward", "--no-air-loop-forward"))[0] == off_b
        assert run(aircc, ("--no-air-loop-forward", "--air-loop-forward"))[0] == on_b
        aggressive = run(aircc, tier="-O3-aggressive")
        aggressive_off = run(aircc, ("--no-air-loop-forward",), tier="-O3-aggressive")
        aggressive_on = run(aircc, ("--air-loop-forward",), tier="-O3-aggressive", verify=True)
        assert aggressive[0] == aggressive_on[0] != aggressive_off[0]
        assert "loop-forward " in aggressive[2] and "loop-forward " not in aggressive_off[2]
        for tier, opts in (("-O2", ()), ("-O3-aggressive", ("--air-schedule=fast",)),
                           ("-O3-aggressive", ("--no-air-cross-ssa",)),
                           ("-O3-aggressive", ("--no-air-cross-alloc",))):
            control = run(aircc, (*opts, "--no-air-loop-forward"), tier=tier)
            forced = run(aircc, (*opts, "--air-loop-forward"), tier=tier)
            assert control[0] == forced[0] and "loop-forward " not in forced[2]
            assert forced[1] == ref_out
        assert aggressive[1] == aggressive_off[1] == aggressive_on[1] == ref_out
        assert "loop-forward prefix_u64 " in aggressive_on[2]

        expected_pos = (
            "prefix_u64", "delta_decode_i32", "delta_decode_i32_idx1",
            "delta_decode_i16", "delta_decode_u16", "delta_decode_i8",
            "delta_decode_u8", "ptr_step_i32", "prefix_xor_sum", "cum_counts_u32", "outer_shift_direct",
        )
        for name in expected_pos:
            assert f"loop-forward {name} " in on_err, f"expected activation for {name}:\n{on_err}"
        for name in ("neg_volatile", "neg_alias_write", "neg_call",
                     "neg_stride2", "neg_branch", "neg_mixed_width",
                     "neg_i32_vs_i64_bound", "neg_split_scaled", "neg_saved_iv"):
            assert f"loop-forward {name} " not in on_err, f"unexpected activation for {name}:\n{on_err}"
    return 0


if __name__ == "__main__":
    sys.exit(main())
