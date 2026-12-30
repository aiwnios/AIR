"""Regression tests for x86-64 memory-operand compare folding soundness."""
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

CC, GCC = map(os.path.abspath, sys.argv[1:3])

CASES = r'''#include <stdint.h>

typedef struct {
  uint32_t ob_refcnt;
  uint32_t flags;
} PyObjLike;

/* CPython 3.15 _Py_IsImmortal / Py_DECREF pattern: signed 32-bit compare of a
 * 32-bit unsigned load must keep signed condition codes (setl/jl, not setb/jb). */
__attribute__((noinline))
int is_immortal_val(const PyObjLike *op) {
  return (int32_t)op->ob_refcnt < 0;
}

__attribute__((noinline))
int is_immortal_branch(const PyObjLike *op) {
  if ((int32_t)op->ob_refcnt < 0) return 11;
  return 22;
}

__attribute__((noinline))
int decref_like(PyObjLike *op) {
  if ((int32_t)op->ob_refcnt < 0) return -1;
  uint32_t r = op->ob_refcnt - 1u;
  op->ob_refcnt = r;
  return (r == 0u) ? 99 : (int)r;
}

__attribute__((noinline))
int cmp_u32_as_s32_imm(const uint32_t *p) {
  int r = 0;
  if ((int32_t)*p < 0) r |= 1;
  if ((int32_t)*p <= -1) r |= 2;
  if ((int32_t)*p >= 0) r |= 4;
  if ((int32_t)*p > -1) r |= 8;
  if ((int32_t)*p < -2) r |= 16;
  if ((int32_t)*p >= -2) r |= 32;
  return r;
}

__attribute__((noinline))
int cmp_u32_as_s32_reg(const uint32_t *p, int32_t rhs) {
  int r = 0;
  if ((int32_t)*p < rhs) r |= 1;
  if ((int32_t)*p <= rhs) r |= 2;
  if ((int32_t)*p > rhs) r |= 4;
  if ((int32_t)*p >= rhs) r |= 8;
  if (rhs < (int32_t)*p) r |= 16;
  if (rhs >= (int32_t)*p) r |= 32;
  return r;
}

__attribute__((noinline))
int cmp_s32_as_u32_reg(const int32_t *p, uint32_t rhs) {
  int r = 0;
  if ((uint32_t)*p < rhs) r |= 1;
  if ((uint32_t)*p <= rhs) r |= 2;
  if ((uint32_t)*p > rhs) r |= 4;
  if ((uint32_t)*p >= rhs) r |= 8;
  return r;
}

__attribute__((noinline))
int cmp_narrow_s32_imm(const uint8_t *u8, const int8_t *s8,
                       const uint16_t *u16, const int16_t *s16) {
  int r = 0;
  if ((int32_t)*u8 < -1) r |= 1;
  if ((int32_t)*u8 >= 128) r |= 2;
  if ((int32_t)*s8 < -1) r |= 4;
  if ((int32_t)*s8 >= 0) r |= 8;
  if ((int32_t)*u16 < -1) r |= 16;
  if ((int32_t)*u16 >= 32768) r |= 32;
  if ((int32_t)*s16 < -1) r |= 64;
  if ((int32_t)*s16 >= 0) r |= 128;
  return r;
}

__attribute__((noinline))
int cmp_narrow_s64_imm(const uint32_t *u32, const int32_t *s32) {
  int r = 0;
  if ((int64_t)*u32 < -1) r |= 1;
  if ((int64_t)*u32 >= 0x80000000LL) r |= 2;
  if ((int64_t)*s32 < -1) r |= 4;
  if ((int64_t)*s32 >= 0) r |= 8;
  return r;
}

/* Intervening store between load+icmp/zero and deferred branch exit must not
 * fold the load across the store. */
__attribute__((noinline))
int store_before_branch_zero(uint32_t *p) {
  uint32_t old = *p;
  int is_zero = (old == 0u);
  *p = 7u;
  if (is_zero) return 101;
  return 202;
}

__attribute__((noinline))
int store_before_branch_lt(uint32_t *p) {
  uint32_t old = *p;
  int neg = ((int32_t)old < 0);
  *p = 0u;
  if (neg) return 303;
  return 404;
}

__attribute__((noinline))
int store_before_branch_eq64(uint64_t *p, uint64_t k) {
  uint64_t old = *p;
  int eq = (old == k);
  *p = k ^ 1ull;
  if (eq) return 505;
  return 606;
}
'''

HARNESS = r'''#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
  uint32_t ob_refcnt;
  uint32_t flags;
} PyObjLike;

extern int is_immortal_val(const PyObjLike *);
extern int is_immortal_branch(const PyObjLike *);
extern int decref_like(PyObjLike *);
extern int cmp_u32_as_s32_imm(const uint32_t *);
extern int cmp_u32_as_s32_reg(const uint32_t *, int32_t);
extern int cmp_s32_as_u32_reg(const int32_t *, uint32_t);
extern int cmp_narrow_s32_imm(const uint8_t *, const int8_t *, const uint16_t *, const int16_t *);
extern int cmp_narrow_s64_imm(const uint32_t *, const int32_t *);
extern int store_before_branch_zero(uint32_t *);
extern int store_before_branch_lt(uint32_t *);
extern int store_before_branch_eq64(uint64_t *, uint64_t);

int main(void) {
  uint64_t h = 1469598103934665603ULL;
  #define MIX(v) do { h ^= (uint64_t)(uint32_t)(v); h *= 1099511628211ULL; } while (0)

  const uint32_t vals32[] = {
    0u, 1u, 2u, 127u, 128u, 255u, 0x7ffffffeu, 0x7fffffffu,
    0x80000000u, 0x80000001u, 0xc0000000u, 0xfffffffeu, 0xffffffffu
  };
  const int n32 = (int)(sizeof(vals32) / sizeof(vals32[0]));
  for (int i = 0; i < n32; i++) {
    PyObjLike o = { vals32[i], 0u };
    MIX(is_immortal_val(&o));
    MIX(is_immortal_branch(&o));
    MIX(decref_like(&o));
    MIX(o.ob_refcnt);
    MIX(cmp_u32_as_s32_imm(&vals32[i]));
    int32_t sv = (int32_t)vals32[i];
    MIX(cmp_narrow_s64_imm(&vals32[i], &sv));
    for (int j = 0; j < n32; j++) {
      MIX(cmp_u32_as_s32_reg(&vals32[i], (int32_t)vals32[j]));
      MIX(cmp_s32_as_u32_reg(&sv, vals32[j]));
    }
    uint32_t tmp = vals32[i];
    MIX(store_before_branch_zero(&tmp));
    MIX(tmp);
    tmp = vals32[i];
    MIX(store_before_branch_lt(&tmp));
    MIX(tmp);
    uint64_t tmp64 = (uint64_t)vals32[i] | ((uint64_t)vals32[i] << 32);
    MIX(store_before_branch_eq64(&tmp64, tmp64));
    MIX((uint32_t)tmp64);
    MIX(store_before_branch_eq64(&tmp64, tmp64 ^ 2ull));
    MIX((uint32_t)tmp64);
  }

  const uint8_t u8v[] = { 0, 1, 127, 128, 254, 255 };
  const uint16_t u16v[] = { 0, 1, 32767, 32768, 65534, 65535 };
  for (int i = 0; i < 6; i++) {
    int8_t s8 = (int8_t)u8v[i];
    int16_t s16 = (int16_t)u16v[i];
    MIX(cmp_narrow_s32_imm(&u8v[i], &s8, &u16v[i], &s16));
  }
  printf("%016llx\n", (unsigned long long)h);
  return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="air-mem-cmp-fold-") as td:
    d = Path(td)
    (d / "cases.c").write_text(CASES)
    (d / "harness.c").write_text(HARNESS)

    sp.run([GCC, "-O2", "-c", d / "cases.c", "-o", d / "gcc_cases.o"], check=True)
    sp.run([GCC, "-O2", "-no-pie", d / "harness.c", d / "gcc_cases.o", "-o", d / "ref"], check=True)
    expected = sp.check_output([d / "ref"], text=True).strip()

    for tag, flags in [("O2", ["-O2"]), ("O3", ["-O3"]), ("O3-native", ["-O3", "-march=native"])]:
        obj = d / f"air_{tag}.o"
        exe = d / f"air_{tag}"
        sp.run([CC, *flags, "-c", d / "cases.c", "-o", obj], check=True)
        sp.run([GCC, "-O2", "-no-pie", d / "harness.c", obj, "-o", exe], check=True)
        got = sp.check_output([exe], text=True).strip()
        assert got == expected, f"{tag} mismatch: got={got} expected={expected}"

        # Verify is_immortal_val still folds cmpl $0, (%rdi) with signed setl (never setb)
        dis = sp.check_output(
            ["objdump", "-d", "--no-show-raw-insn", "--disassemble=is_immortal_val", obj],
            text=True,
        )
        assert "setb" not in dis, f"{tag} is_immortal_val emitted unsigned setb:\n{dis}"
        assert "setl" in dis, f"{tag} is_immortal_val missing signed setl:\n{dis}"
        assert "cmpl" in dis, f"{tag} is_immortal_val lost folded cmpl:\n{dis}"

    print(f"air_c23_x64_mem_cmp_fold: PASS (oracle={expected})")
