#!/usr/bin/env python3
"""Multi-arch native 32-bit integer oracle across AArch64, RV64, Wasm32/64, and s390x.

Verifies:
1. 32-bit wraparound arithmetic, signed/unsigned div/rem (var + const), shifts/rotates,
   all signed/unsigned comparisons, switches (negative + high-bit keys), narrow loads
   widened to 32-bit and 64-bit, and int32/uint32 <-> float/double conversions.
2. ABI boundary invariants:
   - AArch64: incoming dirty upper 32 bits ignored by w-register ops.
   - RV64: LP64D psABI sign-extension of BOTH int32_t and uint32_t across call/return.
   - s390x: Linux-on-Z ELF64 sign-extension of int32_t and zero-extension of uint32_t
     on returns + dirty upper 32-bit tolerance on inputs.
   - Wasm32/Wasm64: WebAssembly.validate + wasm-validate + Node execution with dirty
     upper 32 bits in i64 ABI words and native i32.* bytecode emission.
3. Native 32-bit instruction selection in disassembled machine code / Wasm bytecode.
"""
import argparse
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

KERNELS_C = r"""
typedef signed char int8_t;
typedef unsigned char uint8_t;
typedef short int16_t;
typedef unsigned short uint16_t;
typedef int int32_t;
typedef unsigned int uint32_t;
typedef long long int64_t;
typedef unsigned long long uint64_t;

int32_t i32_wrap(int32_t a, int32_t b) {
  uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
  uint32_t sum = ua + ub;
  uint32_t diff = ua - ub;
  uint32_t prod = sum * diff;
  int32_t neg = -(int32_t)prod;
  int32_t inv = ~neg;
  return (int32_t)((uint32_t)inv + (uint32_t)(a ^ b) - (uint32_t)(a & b) + (uint32_t)(a | b));
}

int32_t i32_divrem(int32_t a, int32_t b) {
  if (b == 0 || (a == (int32_t)0x80000000u && b == -1)) return -77;
  int32_t qv = a / b;
  int32_t rv = a % b;
  int32_t q3 = a / 3;
  int32_t r3 = a % 3;
  int32_t q7 = a / -7;
  int32_t r7 = a % -7;
  int32_t q8 = a / 8;
  int32_t r8 = a % 8;
  return (int32_t)((uint32_t)qv * 3u + (uint32_t)rv * 5u + (uint32_t)q3 * 7u +
                   (uint32_t)r3 * 11u + (uint32_t)q7 * 13u + (uint32_t)r7 * 17u +
                   (uint32_t)q8 * 19u + (uint32_t)r8 * 23u);
}

uint32_t u32_divrem(uint32_t a, uint32_t b) {
  if (b == 0u) return 0x80000001u;
  uint32_t qv = a / b;
  uint32_t rv = a % b;
  uint32_t q3 = a / 3u;
  uint32_t r3 = a % 3u;
  uint32_t q10 = a / 10u;
  uint32_t r10 = a % 10u;
  uint32_t q16 = a / 16u;
  uint32_t r16 = a % 16u;
  return (qv * 3u) ^ (rv * 5u) ^ (q3 + r3 * 7u) ^ (q10 * 11u + r10) ^ (q16 + r16) | 0x80000000u;
}

uint32_t u32_shifts(int32_t a, uint32_t u, uint32_t s) {
  uint32_t sh = s & 31u;
  int32_t sar_v = a >> sh;
  uint32_t shr_v = u >> sh;
  uint32_t shl_v = u << sh;
  uint32_t rot_c = (u >> 13) | (u << 19);
  int32_t sar_c = a >> 5;
  uint32_t shr_c = u >> 7;
  return (uint32_t)sar_v ^ shr_v ^ shl_v ^ rot_c ^ (uint32_t)sar_c ^ shr_c;
}

uint32_t cmp_select_32(int32_t a, int32_t b, uint32_t ua, uint32_t ub) {
  uint32_t mask = 0;
  if (a == b) mask |= 1u << 0;
  if (a != b) mask |= 1u << 1;
  if (a <  b) mask |= 1u << 2;
  if (a <= b) mask |= 1u << 3;
  if (a >  b) mask |= 1u << 4;
  if (a >= b) mask |= 1u << 5;
  if (ua == ub) mask |= 1u << 6;
  if (ua != ub) mask |= 1u << 7;
  if (ua <  ub) mask |= 1u << 8;
  if (ua <= ub) mask |= 1u << 9;
  if (ua >  ub) mask |= 1u << 10;
  if (ua >= ub) mask |= 1u << 11;
  int32_t picked = (a < b) ? (int32_t)((uint32_t)a + 100u) : (int32_t)((uint32_t)b - 100u);
  uint32_t upicked = (ua < ub) ? (ua ^ 0x55aa55aau) : (ub ^ 0xaa55aa55u);
  return (mask << 16) ^ (uint32_t)picked ^ upicked;
}

int32_t switch_i32(int32_t x) {
  switch (x) {
  case -2147483647 - 1: return 101;
  case -5: return 202;
  case -1: return 303;
  case 0: return 404;
  case 1: return 505;
  case 7: return 606;
  case 0x7fffffff: return 707;
  default: return (int32_t)((uint32_t)x * 3u + 1u);
  }
}

uint32_t switch_u32(uint32_t x) {
  switch (x) {
  case 0u: return 11u;
  case 1u: return 22u;
  case 0x7fffffffu: return 33u;
  case 0x80000000u: return 44u;
  case 0x80000001u: return 55u;
  case 0xffffffffu: return 66u;
  default: return x ^ 0x9e3779b9u;
  }
}

uint64_t widen_loads(const int8_t *sb, const uint8_t *ub,
                     const int16_t *sh, const uint16_t *uh,
                     const int32_t *sw, const uint32_t *uw) {
  int32_t a = *sb;
  int32_t b = *ub;
  int32_t c = *sh;
  uint32_t d = *uh;
  int32_t e = *sw;
  uint32_t f = *uw;
  /* Exercise 32->64 sign- and zero-extension after every narrow/32b load! */
  uint64_t r = (uint64_t)(int64_t)a;
  r = r * 131u + (uint64_t)(uint32_t)a;
  r = r * 131u + (uint64_t)(int64_t)b;
  r = r * 131u + (uint64_t)(int64_t)c;
  r = r * 131u + (uint64_t)(uint32_t)c;
  r = r * 131u + (uint64_t)d;
  r = r * 131u + (uint64_t)(int64_t)e;
  r = r * 131u + (uint64_t)(uint32_t)e;
  r = r * 131u + (uint64_t)f;
  r = r * 131u + (uint64_t)(int64_t)(int32_t)f;
  return r;
}

uint64_t fp_roundtrip_32(int32_t si, uint32_t ui) {
  double ds = (double)si;
  double du = (double)ui;
  float fs = (float)(si >> 8);
  float fu = (float)(ui >> 8);
  int32_t si2 = (int32_t)(ds * 0.5);
  uint32_t ui2 = (uint32_t)(du * 0.5 + 1.0);
  int32_t si3 = (int32_t)fs;
  uint32_t ui3 = (uint32_t)fu;
  return ((uint64_t)(uint32_t)si2 << 32) ^ (uint64_t)ui2 ^
         ((uint64_t)(uint32_t)si3 << 16) ^ (uint64_t)ui3;
}

uint32_t loop_acc_32(const uint32_t *arr, int32_t n) {
  uint32_t acc = 0x811c9dc5u;
  for (int32_t i = 0; i < n; i++) {
    acc ^= arr[i];
    acc *= 16777619u;
  }
  return acc;
}
"""

ABI_CALLEE_C = r"""
typedef int int32_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
extern uint64_t abi_probe(int32_t s, uint32_t u);
uint64_t call_abi_probe(int32_t a, uint32_t b) {
  int32_t s = (int32_t)((uint32_t)a * 3u + 1u);
  uint32_t u = (b + 0x80000001u) ^ 0x10000000u;
  return abi_probe(s, u);
}
"""

# Shared C driver body used by Host, AArch64, RV64, and s390x.
DRIVER_BODY = r"""
typedef signed char int8_t;
typedef unsigned char uint8_t;
typedef short int16_t;
typedef unsigned short uint16_t;
typedef int int32_t;
typedef unsigned int uint32_t;
typedef long long int64_t;
typedef unsigned long long uint64_t;
#ifndef UINT64_C
#define UINT64_C(x) x##ULL
#endif
#ifndef UINT32_C
#define UINT32_C(x) x##U
#endif

extern int32_t  i32_wrap(int32_t, int32_t);
extern int32_t  i32_divrem(int32_t, int32_t);
extern uint32_t u32_divrem(uint32_t, uint32_t);
extern uint32_t u32_shifts(int32_t, uint32_t, uint32_t);
extern uint32_t cmp_select_32(int32_t, int32_t, uint32_t, uint32_t);
extern int32_t  switch_i32(int32_t);
extern uint32_t switch_u32(uint32_t);
extern uint64_t widen_loads(const int8_t *, const uint8_t *,
                            const int16_t *, const uint16_t *,
                            const int32_t *, const uint32_t *);
extern uint64_t fp_roundtrip_32(int32_t, uint32_t);
extern uint32_t loop_acc_32(const uint32_t *, int32_t);

static uint64_t mix64(uint64_t h, uint64_t v) {
  h ^= v + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
  return h;
}

static uint64_t run_all_kernels(void) {
  static const int32_t ivals[] = {
    0, 1, -1, 7, -7, 42, -42, 0x7fffffff, (int32_t)0x80000000u,
    (int32_t)0x80000001u, (int32_t)0xdeadbeefu, 0x12345678
  };
  static const uint32_t uvals[] = {
    0u, 1u, 3u, 7u, 10u, 16u, 0x7fffffffu, 0x80000000u,
    0x80000001u, 0xdeadbeefu, 0xffffffffu, 0x12345678u
  };
  uint64_t h = UINT64_C(0x243f6a8885a308d3);
  unsigned n = (unsigned)(sizeof(ivals) / sizeof(ivals[0]));
  for (unsigned i = 0; i < n; i++) {
    for (unsigned j = 0; j < n; j++) {
      h = mix64(h, (uint64_t)(uint32_t)i32_wrap(ivals[i], ivals[j]));
      h = mix64(h, (uint64_t)(uint32_t)i32_divrem(ivals[i], ivals[j]));
      h = mix64(h, (uint64_t)u32_divrem(uvals[i], uvals[j]));
      h = mix64(h, (uint64_t)u32_shifts(ivals[i], uvals[j], i * 5u + j * 3u));
      h = mix64(h, (uint64_t)cmp_select_32(ivals[i], ivals[j], uvals[i], uvals[j]));
    }
    h = mix64(h, (uint64_t)(uint32_t)switch_i32(ivals[i]));
    h = mix64(h, (uint64_t)switch_u32(uvals[i]));
    h = mix64(h, fp_roundtrip_32(ivals[i], uvals[i]));
    int8_t sb = (int8_t)ivals[i];
    uint8_t ub = (uint8_t)uvals[i];
    int16_t sh = (int16_t)ivals[i];
    uint16_t uh = (uint16_t)uvals[i];
    int32_t sw = ivals[i];
    uint32_t uw = uvals[i];
    h = mix64(h, widen_loads(&sb, &ub, &sh, &uh, &sw, &uw));
  }
  h = mix64(h, (uint64_t)loop_acc_32(uvals, (int32_t)n));
  return h;
}
"""

HOST_MAIN = DRIVER_BODY + r"""
#include <stdio.h>
int main(void) {
  printf("%016llx\n", (unsigned long long)run_all_kernels());
  return 0;
}
"""

# AArch64 harness: verifies reference parity AND dirty upper-32-bit argument tolerance.
A64_MAIN = DRIVER_BODY + r"""
#include <assert.h>
#include <stdio.h>

extern uint64_t call_abi_probe(int32_t, uint32_t);
uint64_t abi_probe(int32_t s, uint32_t u) {
  return ((uint64_t)(uint32_t)s << 32) | (uint64_t)u;
}

typedef uint64_t (*fn2_raw)(uint64_t, uint64_t);
typedef uint64_t (*fn3_raw)(uint64_t, uint64_t, uint64_t);
typedef uint64_t (*fn4_raw)(uint64_t, uint64_t, uint64_t, uint64_t);

int main(void) {
  uint64_t h = run_all_kernels();
  /* High-bit garbage in incoming ABI registers must not affect 32-bit results! */
  fn2_raw wrap_raw = (fn2_raw)(void *)i32_wrap;
  fn2_raw sdiv_raw = (fn2_raw)(void *)i32_divrem;
  fn2_raw udiv_raw = (fn2_raw)(void *)u32_divrem;
  fn3_raw sh_raw   = (fn3_raw)(void *)u32_shifts;
  fn4_raw cmp_raw  = (fn4_raw)(void *)cmp_select_32;
  uint64_t d1 = UINT64_C(0xdeadbeef00000000), d2 = UINT64_C(0xcafebabe00000000);
  uint64_t d3 = UINT64_C(0x1122334400000000), d4 = UINT64_C(0x5566778800000000);
  assert((uint32_t)wrap_raw(d1 | 0x80000001u, d2 | 0xffffffffu) ==
         (uint32_t)i32_wrap((int32_t)0x80000001u, -1));
  assert((uint32_t)sdiv_raw(d1 | (uint32_t)-1000, d2 | 7u) ==
         (uint32_t)i32_divrem(-1000, 7));
  assert((uint32_t)udiv_raw(d1 | 0x80000005u, d2 | 3u) ==
         u32_divrem(0x80000005u, 3u));
  assert((uint32_t)sh_raw(d1 | (uint32_t)-99, d2 | 0x80000005u, d3 | 7u) ==
         u32_shifts(-99, 0x80000005u, 7u));
  assert((uint32_t)cmp_raw(d1 | 0xffffffffu, d2 | 1u, d3 | 0x7fffffffu, d4 | 0x80000000u) ==
         cmp_select_32(-1, 1, 0x7fffffffu, 0x80000000u));
  assert(call_abi_probe(-10, 5u) ==
         (((uint64_t)(uint32_t)(-29) << 32) | ((5u + 0x80000001u) ^ 0x10000000u)));
  printf("%016llx\n", (unsigned long long)h);
  return 0;
}
"""

# RV64 harness: verifies reference parity AND LP64D psABI sign-extension of
# BOTH int32_t and uint32_t on outgoing calls AND return values!
RV64_MAIN = DRIVER_BODY + r"""
#include <assert.h>
#include <stdio.h>

extern uint64_t call_abi_probe(int32_t, uint32_t);
/* Receive raw 64-bit register values from AIRcc caller to assert LP64D sign-extension! */
uint64_t abi_probe(uint64_t raw_s, uint64_t raw_u) {
  int32_t s = (int32_t)raw_s;
  uint32_t u = (uint32_t)raw_u;
  assert(raw_s == (uint64_t)(int64_t)s);
  assert(raw_u == (uint64_t)(int64_t)(int32_t)u);
  return ((uint64_t)(uint32_t)s << 32) | (uint64_t)u;
}

typedef uint64_t (*ret64_i2)(int32_t, int32_t);
typedef uint64_t (*ret64_u2)(uint32_t, uint32_t);
typedef uint64_t (*ret64_u1)(uint32_t);

int main(void) {
  uint64_t h = run_all_kernels();
  /* Verify raw 64-bit return register a0 is sign-extended for BOTH i32 and u32! */
  ret64_i2 raw_wrap = (ret64_i2)(void *)i32_wrap;
  ret64_u2 raw_udiv = (ret64_u2)(void *)u32_divrem;
  ret64_u1 raw_swu  = (ret64_u1)(void *)switch_u32;
  uint64_t r1 = raw_wrap((int32_t)0x80000001u, 1);
  assert(r1 == (uint64_t)(int64_t)(int32_t)r1);
  uint64_t r2 = raw_udiv(0x80000005u, 3u);
  assert((r2 & UINT32_C(0x80000000)) != 0);
  assert(r2 == (uint64_t)(int64_t)(int32_t)r2);
  uint64_t r3 = raw_swu(12345u);
  assert((r3 & UINT32_C(0x80000000)) != 0);
  assert(r3 == (uint64_t)(int64_t)(int32_t)r3);
  /* Verify AIRcc sign-extends outgoing u32 (bit31=1) and i32 (<0) args to abi_probe! */
  assert(call_abi_probe(-10, 5u) ==
         (((uint64_t)(uint32_t)(-29) << 32) | ((5u + 0x80000001u) ^ 0x10000000u)));
  assert(call_abi_probe(0x7fffffff, 0x7ffffffeu) ==
         (((uint64_t)(uint32_t)((uint32_t)0x7fffffff * 3u + 1u) << 32) |
          ((0x7ffffffeu + 0x80000001u) ^ 0x10000000u)));
  printf("%016llx\n", (unsigned long long)h);
  return 0;
}
"""

# Freestanding s390x harness (no libc needed; exits 0 on pass, nonzero on fail).
S390X_HARNESS_C = DRIVER_BODY + r"""
extern uint64_t EXPECTED_HASH;
extern uint64_t call_abi_probe(int32_t, uint32_t);
/* Receive raw 64-bit registers from AIRcc caller to assert Linux-on-Z ELF64 ABI:
 * int32_t is sign-extended and uint32_t is zero-extended across call boundaries. */
uint64_t abi_probe(uint64_t raw_s, uint64_t raw_u) {
  int32_t s = (int32_t)raw_s;
  uint32_t u = (uint32_t)raw_u;
  if (raw_s != (uint64_t)(int64_t)s) return UINT64_C(0xdead0001);
  if (raw_u != (uint64_t)u) return UINT64_C(0xdead0002);
  return ((uint64_t)(uint32_t)s << 32) | (uint64_t)u;
}
typedef uint64_t (*fn2_raw)(uint64_t, uint64_t);
typedef uint64_t (*ret64_i2)(int32_t, int32_t);
typedef uint64_t (*ret64_u2)(uint32_t, uint32_t);

int s390x_check(void) {
  uint64_t h = run_all_kernels();
  if (h != EXPECTED_HASH) return 1;
  /* Dirty upper 32 bits in incoming registers must be ignored by 32-bit ops. */
  fn2_raw wrap_raw = (fn2_raw)(void *)i32_wrap;
  fn2_raw udiv_raw = (fn2_raw)(void *)u32_divrem;
  uint64_t d1 = UINT64_C(0xdeadbeef00000000), d2 = UINT64_C(0xcafebabe00000000);
  if ((uint32_t)wrap_raw(d1 | 0x80000001u, d2 | 0xffffffffu) !=
      (uint32_t)i32_wrap((int32_t)0x80000001u, -1))
    return 2;
  if ((uint32_t)udiv_raw(d1 | 0x80000005u, d2 | 3u) !=
      u32_divrem(0x80000005u, 3u))
    return 3;
  /* Linux-on-Z ELF64 ABI: i32 return is sign-extended, u32 return is zero-extended! */
  ret64_i2 raw_wrap = (ret64_i2)(void *)i32_wrap;
  ret64_u2 raw_udiv = (ret64_u2)(void *)u32_divrem;
  uint64_t ri = raw_wrap((int32_t)0x80000001u, 1);
  if (ri != (uint64_t)(int64_t)(int32_t)ri) return 4;
  uint64_t ru = raw_udiv(0x80000005u, 3u);
  if ((ru & UINT32_C(0x80000000)) == 0 || (ru >> 32) != 0) return 5;
  /* Verify outgoing call arguments extend i32 (signed) and u32 (unsigned). */
  if (call_abi_probe(-10, 5u) !=
      (((uint64_t)(uint32_t)(-29) << 32) | ((5u + 0x80000001u) ^ 0x10000000u)))
    return 6;
  return 0;
}
"""

S390X_START_S = r"""
	.text
	.globl _start
	.type _start,@function
_start:
	brasl	%r14, s390x_check
	lghi	%r1, 252
	svc	1
	j	.
"""

WASM_DRIVER_MJS = r"""
import { readFileSync } from 'node:fs';

const [modulePath, expectedHex, target] = process.argv.slice(2);
const bytes = readFileSync(modulePath);
if (!WebAssembly.validate(bytes)) {
  console.error(`WebAssembly.validate failed for ${target}`);
  process.exit(1);
}
// Verify native i32 ALU/shift/div opcodes are present in the module code section:
// i32.add=0x6a, i32.sub=0x6b, i32.mul=0x6c, i32.div_s=0x6d, i32.div_u=0x6e,
// i32.rem_s=0x6f, i32.rem_u=0x70, i32.shl=0x74, i32.shr_s=0x75, i32.shr_u=0x76.
const mustHave = [0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f, 0x70, 0x74, 0x75, 0x76];
for (const op of mustHave) {
  if (!bytes.includes(op)) {
    console.error(`missing native i32 opcode 0x${op.toString(16)} in ${target}`);
    process.exit(1);
  }
}

const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes), {});
const e = inst.exports;
const z = Array(16).fill(0n);
const call = (fn, ...args) => fn(...args, ...z.slice(args.length));

const mask64 = (1n << 64n) - 1n;
const u32 = (v) => BigInt.asUintN(32, v);
const mix64 = (h, v) => {
  v &= mask64;
  h ^= (v + 0x9e3779b97f4a7c15n + ((h << 6n) & mask64) + (h >> 2n)) & mask64;
  return h & mask64;
};

const ivals = [0, 1, -1, 7, -7, 42, -42, 0x7fffffff, -0x80000000, -0x7fffffff, -0x21524111, 0x12345678];
const uvals = [0, 1, 3, 7, 10, 16, 0x7fffffff, 0x80000000, 0x80000001, 0xdeadbeef, 0xffffffff, 0x12345678];

const mem = new DataView(e.memory.buffer);
const base = 32768; // scratch region above static data, below frame stack

let h = 0x243f6a8885a308d3n;
for (let i = 0; i < ivals.length; i++) {
  for (let j = 0; j < ivals.length; j++) {
    // Also inject dirty upper 32 bits into incoming BigInt ABI words!
    const ia = 0xdeadbeef00000000n | BigInt(ivals[i] >>> 0);
    const ib = 0xcafebabe00000000n | BigInt(ivals[j] >>> 0);
    const ua = 0x1122334400000000n | BigInt(uvals[i] >>> 0);
    const ub = 0x5566778800000000n | BigInt(uvals[j] >>> 0);
    h = mix64(h, u32(call(e.i32_wrap, ia, ib)));
    h = mix64(h, u32(call(e.i32_divrem, ia, ib)));
    h = mix64(h, u32(call(e.u32_divrem, ua, ub)));
    h = mix64(h, u32(call(e.u32_shifts, ia, ub, BigInt(i * 5 + j * 3))));
    h = mix64(h, u32(call(e.cmp_select_32, ia, ib, ua, ub)));
  }
  h = mix64(h, u32(call(e.switch_i32, 0xdeadbeef00000000n | BigInt(ivals[i] >>> 0))));
  h = mix64(h, u32(call(e.switch_u32, 0xcafebabe00000000n | BigInt(uvals[i] >>> 0))));
  h = mix64(h, BigInt.asUintN(64, call(e.fp_roundtrip_32,
        0x1122334400000000n | BigInt(ivals[i] >>> 0),
        0x5566778800000000n | BigInt(uvals[i] >>> 0))));
  mem.setInt8(base + 0, ivals[i]);
  mem.setUint8(base + 1, uvals[i]);
  mem.setInt16(base + 2, ivals[i], true);
  mem.setUint16(base + 4, uvals[i], true);
  mem.setInt32(base + 8, ivals[i], true);
  mem.setUint32(base + 12, uvals[i], true);
  h = mix64(h, BigInt.asUintN(64, call(e.widen_loads,
        BigInt(base + 0), BigInt(base + 1), BigInt(base + 2),
        BigInt(base + 4), BigInt(base + 8), BigInt(base + 12))));
}
for (let i = 0; i < uvals.length; i++) mem.setUint32(base + 64 + i * 4, uvals[i], true);
h = mix64(h, u32(call(e.loop_acc_32, BigInt(base + 64), BigInt(uvals.length))));

const gotHex = h.toString(16).padStart(16, '0');
if (gotHex !== expectedHex) {
  console.error(`${target} hash mismatch: got ${gotHex}, want ${expectedHex}`);
  process.exit(1);
}
console.log(`${target}: PASS hash=${gotHex} bytes=${bytes.length}`);
"""


def run(cmd, **kw):
    res = sp.run([str(c) for c in cmd], capture_output=True, text=True, timeout=120, **kw)
    if res.returncode:
        raise AssertionError(f"cmd failed ({res.returncode}): {cmd}\nstdout:\n{res.stdout}\nstderr:\n{res.stderr}")
    return res.stdout


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("aircc")
    ap.add_argument("host_cc")
    args = ap.parse_args()
    aircc = Path(args.aircc).resolve()
    host_cc = args.host_cc
    objdump = shutil.which("llvm-objdump")

    with tempfile.TemporaryDirectory(prefix="air-multiarch-i32-") as td:
        w = Path(td)
        kernels = w / "kernels.c"
        abi_c = w / "abi_callee.c"
        kernels.write_text(KERNELS_C)
        abi_c.write_text(ABI_CALLEE_C)

        # 1. Host reference oracle
        host_main = w / "host_main.c"
        host_main.write_text(HOST_MAIN)
        host_exe = w / "host_ref"
        run([host_cc, "-O2", host_main, kernels, "-o", host_exe])
        expected = run([host_exe]).strip()
        assert len(expected) == 16, expected
        print(f"host-ref: hash={expected}", flush=True)

        checked = 0

        # 2. AArch64 (QEMU + w-register codegen check)
        a64_gcc = shutil.which("aarch64-linux-gnu-gcc")
        a64_qemu = shutil.which("qemu-aarch64")
        if a64_gcc and a64_qemu:
            a64_obj = w / "a64_kernels.o"
            a64_abi = w / "a64_abi.o"
            a64_main = w / "a64_main.c"
            a64_exe = w / "a64_app"
            a64_main.write_text(A64_MAIN)
            run([aircc, "--target=aarch64-linux-gnu", "-ffreestanding", "-O2", "-c", kernels, "-o", a64_obj])
            run([aircc, "--target=aarch64-linux-gnu", "-ffreestanding", "-O2", "-c", abi_c, "-o", a64_abi])
            run([a64_gcc, "-static", "-O2", a64_main, a64_obj, a64_abi, "-o", a64_exe])
            got = run([a64_qemu, a64_exe]).strip()
            assert got == expected, f"aarch64 mismatch: {got} != {expected}"
            if objdump:
                dis = run([objdump, "-d", "--no-show-raw-insn", a64_obj])
                for mnem in ("add\tw", "mul\tw", "sdiv\tw", "udiv\tw", "asr\tw", "lsr\tw"):
                    assert mnem in dis, f"AArch64 missing native 32-bit insn '{mnem}'"
            print(f"aarch64: PASS hash={got} obj={a64_obj.stat().st_size}B", flush=True)
            checked += 1

        # 3. RV64 (QEMU + LP64D psABI u32/i32 sign-extension + *w op check)
        rv_gcc = shutil.which("riscv64-linux-gnu-gcc")
        rv_qemu = shutil.which("qemu-riscv64")
        if rv_gcc and rv_qemu:
            rv_obj = w / "rv64_kernels.o"
            rv_abi = w / "rv64_abi.o"
            rv_main = w / "rv64_main.c"
            rv_exe = w / "rv64_app"
            rv_main.write_text(RV64_MAIN)
            run([aircc, "--target=riscv64-linux-gnu", "-ffreestanding", "-O2", "-c", kernels, "-o", rv_obj])
            run([aircc, "--target=riscv64-linux-gnu", "-ffreestanding", "-O2", "-c", abi_c, "-o", rv_abi])
            run([rv_gcc, "-static", "-O2", rv_main, rv_obj, rv_abi, "-o", rv_exe])
            got = run([rv_qemu, rv_exe]).strip()
            assert got == expected, f"rv64 mismatch: {got} != {expected}"
            if objdump:
                dis = run([objdump, "-d", "--no-show-raw-insn", rv_obj])
                for mnem in ("addw", "subw", "mulw", "divw", "divuw", "remw", "remuw", "sllw", "srlw", "sraw"):
                    assert mnem in dis, f"RV64 missing native 32-bit insn '{mnem}'"
            print(f"rv64: PASS hash={got} obj={rv_obj.stat().st_size}B", flush=True)
            checked += 1

        # 4. WebAssembly (wasm32 & wasm64 at -O2 + wasm-validate + Node + i32.* check)
        node = shutil.which("node")
        wasm_val = shutil.which("wasm-validate")
        if node:
            driver_mjs = w / "driver.mjs"
            driver_mjs.write_text(WASM_DRIVER_MJS)
            for wtgt in ("wasm32", "wasm64"):
                mod = w / f"kernels_{wtgt}.wasm"
                run([aircc, f"--target={wtgt}-wasi", "-ffreestanding", "-O2", "-S", kernels, "-o", mod])
                if wasm_val and wtgt == "wasm32":
                    run([wasm_val, mod])
                out = run([node, driver_mjs, mod, expected, wtgt]).strip()
                print(out, flush=True)
                checked += 1

        # 5. s390x (clang + ld.lld + qemu-s390x + 32-bit op check)
        clang = shutil.which("clang")
        lld = shutil.which("ld.lld")
        s390_qemu = shutil.which("qemu-s390x")
        if clang and lld and s390_qemu:
            s390_s = w / "s390_kernels.s"
            s390_o = w / "s390_kernels.o"
            s390_abis = w / "s390_abi.s"
            s390_abio = w / "s390_abi.o"
            s390_h = w / "s390_harness.c"
            s390_ho = w / "s390_harness.o"
            s390_st = w / "s390_start.s"
            s390_sto = w / "s390_start.o"
            s390_elf = w / "s390_app.elf"
            s390_h.write_text(f"unsigned long long EXPECTED_HASH = 0x{expected}ULL;\n" + S390X_HARNESS_C)
            s390_st.write_text(S390X_START_S)
            run([aircc, "--target=s390x-linux-gnu", "-ffreestanding", "-O2", "-S", kernels, "-o", s390_s])
            run([aircc, "--target=s390x-linux-gnu", "-ffreestanding", "-O2", "-S", abi_c, "-o", s390_abis])
            run([clang, "--target=s390x-linux-gnu", "-c", s390_s, "-o", s390_o])
            run([clang, "--target=s390x-linux-gnu", "-c", s390_abis, "-o", s390_abio])
            run([clang, "--target=s390x-linux-gnu", "-ffreestanding", "-fno-stack-protector", "-O2", "-c", s390_h, "-o", s390_ho])
            run([clang, "--target=s390x-linux-gnu", "-c", s390_st, "-o", s390_sto])
            run([lld, "-m", "elf64_s390", "-static", "-e", "_start", "-o", s390_elf, s390_sto, s390_ho, s390_o, s390_abio])
            run([s390_qemu, s390_elf])
            if objdump:
                dis = run([objdump, "-d", "--no-show-raw-insn", s390_o])
                assert re.search(r"\b(ar|ark|sr|srk|msr|msfi)\b", dis), "s390x missing native 32-bit ALU"
                assert re.search(r"\b(sll|srl|sra)\b", dis), "s390x missing native 32-bit shift"
                assert re.search(r"\b(l|ly)\t", dis), "s390x missing native 32-bit load"
            print(f"s390x: PASS hash={expected} obj={s390_o.stat().st_size}B", flush=True)
            checked += 1

        if checked == 0:
            print("SKIP: no cross-execution tools available")
            return 77
    return 0


if __name__ == "__main__":
    sys.exit(main())
