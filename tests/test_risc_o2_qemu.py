#!/usr/bin/env python3
"""Cross-execute AArch64 and RV64 O2 codegen fixtures under qemu-aarch64 / qemu-riscv64."""
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

A64_HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern uint64_t a64_i32_arith(uint64_t a, uint64_t b);
extern uint64_t a64_u32_div_sel(uint64_t a, uint64_t b);
extern uint64_t a64_u32_load_add(const uint32_t *p, uint64_t b);
extern uint64_t a64_zext_add_fused(uint64_t a, uint64_t b);
extern uint64_t a64_fp_indexed(double *dst, const double *src, uint64_t idx1, uint64_t idx2);
extern uint64_t a64_ldp_stp_w(const uint32_t *src, uint32_t *dst);
extern uint64_t a64_ldp_stp_q(const uint8_t *src, uint8_t *dst);
extern uint64_t a64_idioms(uint64_t a, uint64_t b, uint64_t c);
extern int64_t  a64_direct_jnz(int64_t a, int64_t b);
extern uint64_t a64_large_cfg_licm(uint64_t n, uint64_t a, uint64_t b);

int main(void) {
  /* Native i32 arith with dirty upper 32 bits in incoming ABI regs! */
  int32_t cases[][2] = {{17, 5}, {-100, 33}, {0x7fffffff, 1}, {(int32_t)0x80000000u, -1}, {0, 0}};
  for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
    int32_t a = cases[i][0], b = cases[i][1];
    uint64_t da = (UINT64_C(0xdeadbeef) << 32) | (uint32_t)a;
    uint64_t db = (UINT64_C(0xcafebabe) << 32) | (uint32_t)b;
    uint32_t want = (uint32_t)((int32_t)((uint32_t)(a + b) * (uint32_t)(a - b)) +
                               (a >> 3) + (int32_t)((uint32_t)b << 2));
    uint64_t got = a64_i32_arith(da, db);
    assert(got == (uint64_t)want);
  }
  /* Native u32 div/rem/cmp/csel */
  uint32_t ucases[][2] = {{100u, 7u}, {5u, 100u}, {0x80000000u, 3u}, {0x7fffffffu, 0x80000000u}, {0xffffffffu, 0x80000000u}};
  for (unsigned i = 0; i < sizeof(ucases)/sizeof(ucases[0]); i++) {
    uint32_t a = ucases[i][0], b = ucases[i][1];
    uint64_t da = (UINT64_C(0x11223344) << 32) | a;
    uint64_t db = (UINT64_C(0x55667788) << 32) | b;
    uint32_t want = (a < b) ? (a / b) : (a % b);
    assert(a64_u32_div_sel(da, db) == (uint64_t)want);
  }
  /* Native u32 load + add */
  uint32_t cell = 0x80000005u;
  assert(a64_u32_load_add(&cell, UINT64_C(0xffffffff00000007)) == 0x8000000cu);
  /* 64-bit IR ZEXT(4, ADD) fusion */
  assert(a64_zext_add_fused(UINT64_C(0xdeadbeef80000001), UINT64_C(0x1234567880000002)) == 3u);
  /* FP indexed load/store */
  double src_f[8] = {1.5, -2.25, 3.75, 4.0, 5.5, 6.25, 7.0, 8.125}, dst_f[8] = {0};
  for (unsigned i = 0; i < 8; i++) {
    assert(a64_fp_indexed(dst_f, src_f, i, 7 - i) == 0);
    assert(dst_f[7 - i] == src_f[i] + 1.0);
  }
  /* LDP/STP W */
  uint32_t sw[2] = {0x12345678u, 0x9abcdef0u}, dw[2] = {0, 0};
  assert(a64_ldp_stp_w(sw, dw) == (uint64_t)sw[0] + (uint64_t)sw[1]);
  assert(dw[0] == sw[0] && dw[1] == sw[1]);
  /* LDP/STP Q */
  uint8_t sq[32], dq[32];
  for (unsigned i = 0; i < 32; i++) { sq[i] = (uint8_t)(i * 7 + 3); dq[i] = 0; }
  assert(a64_ldp_stp_q(sq, dq) == 0);
  assert(!memcmp(sq, dq, 32));
  /* MADD + ROR + BIC + CTZ + BSR64 */
  {
    uint64_t a = 0x123456789abcdef0ULL, b = 0x10003ULL, c = 0x55aaULL;
    uint64_t m = a + b * c;
    uint64_t r = (m >> 13) | (m << 51);
    uint64_t x = r & ~c;
    uint64_t want = x + (uint64_t)__builtin_ctzll(x) + (uint64_t)(63 - __builtin_clzll(x));
    assert(a64_idioms(a, b, c) == want);
  }
  /* Direct relaxed JNZ with fallthrough inversion */
  assert(a64_direct_jnz(-5, 3) == 111);
  assert(a64_direct_jnz(3, 3) == 222);
  assert(a64_direct_jnz(10, -2) == 222);
  /* 80-block CFG + AirLoopInfo LICM */
  assert(a64_large_cfg_licm(10, 6, 9) == 10ULL * (6ULL * 9ULL + 7ULL));
  puts("A64_QEMU_O2_PASS");
  return 0;
}
"""

RV64_HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

extern int64_t  rv64_i32_arith(int64_t a, int64_t b);
extern int64_t  rv64_u32_div_sel(int64_t a, int64_t b);
extern int64_t  rv64_u32_load_add(const uint32_t *p, int64_t b);
extern int64_t  rv64_sext_add_fused(uint64_t a, uint64_t b);
extern int64_t  rv64_direct_jnz(int64_t a, int64_t b);
extern uint64_t rv64_zba_zbb(uint64_t base, uint64_t idx, uint64_t y);
extern uint64_t rv64_large_cfg_licm(uint64_t n, uint64_t a, uint64_t b);

int main(void) {
  /* Native i32 arith (RV64 psABI sign-extended inputs & outputs) */
  int32_t cases[][2] = {{17, 5}, {-100, 33}, {0x7fffffff, 1}, {(int32_t)0x80000000u, -1}, {0, 0}};
  for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
    int32_t a = cases[i][0], b = cases[i][1];
    int32_t want = (int32_t)((int32_t)((uint32_t)(a + b) * (uint32_t)(a - b)) +
                             (a >> 3) + (int32_t)((uint32_t)b << 2));
    int64_t got = rv64_i32_arith((int64_t)a, (int64_t)b);
    assert(got == (int64_t)want);
  }
  /* Native u32 div/rem/cmp/select (signed-extended 32-bit u32 per RV64 psABI!) */
  uint32_t ucases[][2] = {{100u, 7u}, {5u, 100u}, {0x80000000u, 3u}, {0x7fffffffu, 0x80000000u}, {0xffffffffu, 0x80000000u}};
  for (unsigned i = 0; i < sizeof(ucases)/sizeof(ucases[0]); i++) {
    uint32_t a = ucases[i][0], b = ucases[i][1];
    uint32_t want = (a < b) ? (a / b) : (a % b);
    int64_t got = rv64_u32_div_sel((int64_t)(int32_t)a, (int64_t)(int32_t)b);
    assert(got == (int64_t)(int32_t)want);
  }
  /* Native u32 load + add: 0x80000005 + 7 = 0x8000000c -> sign-extended 0xffffffff8000000c! */
  uint32_t cell = 0x80000005u;
  assert(rv64_u32_load_add(&cell, 7) == (int64_t)(int32_t)0x8000000cu);
  /* 64-bit IR SEXT(4, ADD) fusion */
  assert(rv64_sext_add_fused(UINT64_C(0x1111111180000001), UINT64_C(0x2222222200000002)) ==
         (int64_t)(int32_t)0x80000003u);
  /* Direct relaxed JNZ with fallthrough inversion */
  assert(rv64_direct_jnz(-5, 3) == 111);
  assert(rv64_direct_jnz(3, 3) == 222);
  assert(rv64_direct_jnz(10, -2) == 222);
  /* Zba + Zbb idioms */
  {
    uint64_t base = 0x100000ULL, idx = 0xdeadbeef00000023ULL, y = 0x100090ULL;
    uint64_t sh = base + (((uint64_t)(uint32_t)idx) << 2);
    uint64_t mn = ((int64_t)sh < (int64_t)y) ? sh : y;
    uint64_t mx = (mn > idx) ? mn : idx;
    uint64_t rot = (mx >> 7) | (mx << 57);
    uint64_t an = rot & ~y;
    uint64_t want = (uint64_t)__builtin_ctzll(an) + (uint64_t)(63 - __builtin_clzll(an)) +
                    (uint64_t)(int64_t)(int8_t)an + (uint64_t)(uint16_t)an;
    assert(rv64_zba_zbb(base, idx, y) == want);
  }
  /* 80-block CFG + AirLoopInfo LICM */
  assert(rv64_large_cfg_licm(10, 6, 9) == 10ULL * (6ULL * 9ULL + 7ULL));
  puts("RV64_QEMU_O2_PASS");
  return 0;
}
"""

def main():
    emitter = str(Path(sys.argv[1]).resolve())
    a64_gcc = shutil.which("aarch64-linux-gnu-gcc")
    a64_qemu = shutil.which("qemu-aarch64")
    rv_gcc = shutil.which("riscv64-linux-gnu-gcc")
    rv_qemu = shutil.which("qemu-riscv64")
    if not (a64_gcc and a64_qemu) and not (rv_gcc and rv_qemu):
        print("Neither AArch64 nor RV64 cross-toolchain/QEMU found; skipping")
        sys.exit(77)

    with tempfile.TemporaryDirectory(prefix="air-risc-o2-qemu-") as td:
        root = Path(td)
        cmd = [emitter]
        if a64_gcc and a64_qemu:
            cmd += ["--emit-a64", str(root / "a64.s")]
        if rv_gcc and rv_qemu:
            cmd += ["--emit-rv64", str(root / "rv64.s")]
        sp.run(cmd, check=True)

        if a64_gcc and a64_qemu:
            (root / "a64_main.c").write_text(A64_HARNESS)
            sp.run([a64_gcc, "-O2", "-static", str(root / "a64_main.c"),
                    str(root / "a64.s"), "-o", str(root / "a64_check")], check=True)
            out = sp.check_output([a64_qemu, str(root / "a64_check")], text=True)
            assert "A64_QEMU_O2_PASS" in out, out
            print(out.strip())

        if rv_gcc and rv_qemu:
            (root / "rv64_main.c").write_text(RV64_HARNESS)
            sp.run([rv_gcc, "-O2", "-static", "-march=rv64gc_zba_zbb",
                    str(root / "rv64_main.c"), str(root / "rv64.s"),
                    "-o", str(root / "rv64_check")], check=True)
            out = sp.check_output([rv_qemu, str(root / "rv64_check")], text=True)
            assert "RV64_QEMU_O2_PASS" in out, out
            print(out.strip())

if __name__ == "__main__":
    main()
