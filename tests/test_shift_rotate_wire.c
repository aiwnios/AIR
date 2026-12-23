/* Wire and native-execution contract test for air/shift_rotate.h.
 *
 * Verifies:
 * 1. Descriptor validation rejects invalid op/width/signedness/mask/carrier
 *    combinations without mutating *result.
 * 2. Native x86-64 code compiled via air_compile for SHL, SHR, SAR, ROL, and
 *    ROR across 8/16/32/64-bit signed and unsigned widths matches an
 *    independent C oracle, including zero, width-1, width, >width, and
 *    negative counts. */
#undef NDEBUG
#include "air/air.h"
#include "air/shift_rotate.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct {
  AirFunction *f;
} EmitCtx;

static unsigned test_emit(void *ctx, AirValue v) {
  AirFunction *f = ((EmitCtx *)ctx)->f;
  assert(f->nv < f->vcap);
  f->v[f->nv] = v;
  return f->nv++;
}

typedef uint64_t (*BinFn)(uint64_t, uint64_t);

/* The wire contract is portable; the native-execution half can only run the
 * code generator of the host it executes on. */
#if defined(__x86_64__)
#define TEST_NATIVE_TARGET AIR_TARGET_X64_SYSV
#elif defined(__aarch64__)
#define TEST_NATIVE_TARGET AIR_TARGET_AARCH64
#elif defined(__riscv) && __riscv_xlen == 64
#define TEST_NATIVE_TARGET AIR_TARGET_RV64
#else
#define TEST_NATIVE_TARGET AIR_TARGET_X64_SYSV
#define TEST_NATIVE_EXECUTION 0
#endif
#ifndef TEST_NATIVE_EXECUTION
#define TEST_NATIVE_EXECUTION 1
#endif

static uint64_t run_shift_rotate(AirShiftRotateDesc desc, uint64_t a, uint64_t b) {
  AirFunction f = {0};
  f.vcap = 64;
  f.v = calloc(f.vcap, sizeof *f.v);
  f.bcap = 1;
  f.nb = 1;
  f.block = calloc(f.bcap, sizeof *f.block);
  uint8_t pf[2] = {0, 0};
  f.argc = 2;
  f.param_f64 = pf;

  EmitCtx ctx = {&f};
  unsigned pa = test_emit(&ctx, (AirValue){.op = AIR_ARG, .type = desc.carrier, .imm = 0});
  unsigned pb = test_emit(&ctx, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1});
  unsigned res = 0xdeadbeefu;
  assert(air_lower_shift_rotate(&ctx, test_emit, desc, pa, pb, &res));
  assert(res < f.nv);
  f.block[0].start = 0;
  f.block[0].end = f.nv;
  f.block[0].exit = AIR_RET;
  f.block[0].result = res;

  AirMachineCode code = {0};
  AirRelocs rel = {0};
  AirCompileError err = {0};
  int ok = air_compile_detailed(TEST_NATIVE_TARGET, &f, &code, &rel, &err);
  if (!ok || code.size == 0) {
    fprintf(stderr, "air_compile_detailed failed: %s\n", err.message ? err.message : "(null)");
    assert(ok && code.size > 0);
  }

  uint64_t out = 0;
#if TEST_NATIVE_EXECUTION
  void *mem = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, code.bytes, code.size);
  out = ((BinFn)mem)(a, b);
  munmap(mem, 4096);
#else
  (void)a; (void)b;
#endif
  air_machine_code_dispose(&code);
  air_relocs_dispose(&rel);
  free(f.v);
  free(f.block);
  return out;
}

static uint64_t mask_width(unsigned bits) {
  return bits == 64 ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
}

static uint64_t sext_width(uint64_t v, unsigned bits) {
  if (bits == 64) return v;
  uint64_t m = mask_width(bits);
  v &= m;
  uint64_t sign = UINT64_C(1) << (bits - 1u);
  return (v ^ sign) - sign;
}

static uint64_t oracle_rotate(bool right, unsigned bits, uint64_t a, uint64_t b,
                              bool sign_ext) {
  uint64_t m = mask_width(bits);
  uint64_t x = a & m;
  unsigned c = (unsigned)(b & (bits - 1u));
  uint64_t r = c == 0 ? x
             : right ? ((x >> c) | (x << (bits - c))) & m
                     : ((x << c) | (x >> (bits - c))) & m;
  return sign_ext ? sext_width(r, bits) : r;
}

int main(void) {
  /* 1. Validation: reject invalid descriptors without touching *result. */
  const AirShiftRotateDesc bad[] = {
    {AIR_SHIFT_SHL, 0, false, AIR_U64, AIR_SHIFT_MASK_NONE, true},
    {AIR_SHIFT_SHL, 65, false, AIR_U64, AIR_SHIFT_MASK_NONE, true},
    {AIR_SHIFT_SAR, 32, false, AIR_U64, AIR_SHIFT_MASK_NONE, true},  /* SAR requires signed */
    {AIR_SHIFT_SHR, 32, true, AIR_I64, AIR_SHIFT_MASK_NONE, true},   /* SHR requires unsigned */
    {AIR_SHIFT_SHL, 12, false, AIR_U64, AIR_SHIFT_MASK_WIDTH, true}, /* non-pow2 width mask */
    {AIR_ROTATE_ROL, 12, false, AIR_U64, AIR_SHIFT_MASK_WIDTH, true},/* non-pow2 rotate */
    {AIR_ROTATE_ROR, 32, false, AIR_U64, AIR_SHIFT_MASK_NONE, true}, /* rotate requires width mask */
    {AIR_SHIFT_SHL, 32, false, AIR_F64, AIR_SHIFT_MASK_NONE, true},  /* non-integer carrier */
    {(AirShiftRotateOp)9, 32, false, AIR_U64, AIR_SHIFT_MASK_NONE, true},
  };
  for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) {
    unsigned sentinel = 12345u;
    AirFunction f = {0};
    EmitCtx ctx = {&f};
    assert(!air_lower_shift_rotate(&ctx, test_emit, bad[i], 0, 1, &sentinel));
    assert(sentinel == 12345u);
  }

  /* 2. Native execution of shifts across 8/16/32/64-bit signed & unsigned. */
  static const unsigned widths[] = {8, 16, 32, 64};
  static const uint64_t inputs[] = {
    UINT64_C(0x0000000000000000),
    UINT64_C(0x0000000000000001),
    UINT64_C(0x00000000000000a5),
    UINT64_C(0x0000000080001234),
    UINT64_C(0xf0e1d2c3b4a59687),
    UINT64_C(0xffffffffffffffff),
  };
  static const uint64_t counts[] = {0, 1, 3, 7, 8, 15, 16, 31, 32, 63, 64, (uint64_t)-1, (uint64_t)-5};

  for (unsigned wi = 0; wi < 4; ++wi) {
    unsigned bits = widths[wi];
    for (unsigned ii = 0; ii < sizeof inputs / sizeof *inputs; ++ii) {
      uint64_t raw = inputs[ii];
      uint64_t u_in = raw & mask_width(bits);
      uint64_t s_in = sext_width(raw, bits);
      for (unsigned ci = 0; ci < sizeof counts / sizeof *counts; ++ci) {
        uint64_t cnt = counts[ci];
        unsigned mc = (unsigned)(cnt & (bits - 1u));

        /* Width-masked SHL (unsigned) */
        AirShiftRotateDesc d_shl = {AIR_SHIFT_SHL, bits, false, AIR_U64, AIR_SHIFT_MASK_WIDTH, true};
        assert(run_shift_rotate(d_shl, u_in, cnt) == ((u_in << mc) & mask_width(bits)));

        /* Width-masked SHR (unsigned) */
        AirShiftRotateDesc d_shr = {AIR_SHIFT_SHR, bits, false, AIR_U64, AIR_SHIFT_MASK_WIDTH, true};
        assert(run_shift_rotate(d_shr, u_in, cnt) == ((u_in >> mc) & mask_width(bits)));

        /* Width-masked SAR (signed) */
        AirShiftRotateDesc d_sar = {AIR_SHIFT_SAR, bits, true, AIR_I64, AIR_SHIFT_MASK_WIDTH, true};
        uint64_t exp_sar = sext_width((uint64_t)((int64_t)s_in >> mc), bits);
        assert(run_shift_rotate(d_sar, s_in, cnt) == exp_sar);

        /* ROL & ROR (unsigned & signed-normalized, including dirty high bits in raw) */
        AirShiftRotateDesc d_rol_u = {AIR_ROTATE_ROL, bits, false, AIR_U64, AIR_SHIFT_MASK_WIDTH, true};
        assert(run_shift_rotate(d_rol_u, raw, cnt) == oracle_rotate(false, bits, raw, cnt, false));

        AirShiftRotateDesc d_ror_u = {AIR_ROTATE_ROR, bits, false, AIR_U64, AIR_SHIFT_MASK_WIDTH, true};
        assert(run_shift_rotate(d_ror_u, raw, cnt) == oracle_rotate(true, bits, raw, cnt, false));

        AirShiftRotateDesc d_rol_s = {AIR_ROTATE_ROL, bits, true, AIR_I64, AIR_SHIFT_MASK_WIDTH, true};
        assert(run_shift_rotate(d_rol_s, raw, cnt) == oracle_rotate(false, bits, raw, cnt, true));
      }
    }
  }
  return 0;
}
