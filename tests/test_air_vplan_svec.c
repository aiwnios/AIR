#define _GNU_SOURCE
#undef NDEBUG
#include "air/block_ir.h"
#include "air/block_slp_f32.h"
#include "air/block_vectorize_counted.h"
#include "air/cpu.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

static int has_op(const AirFunction *f, AirOp op) {
  for (unsigned i = 0; i < f->nv; ++i)
    if (f->v[i].op == op) return 1;
  return 0;
}

static int has_lane_rr(const AirFunction *f, int lane) {
  for (unsigned i = 0; i < f->nv; ++i)
    if (f->v[i].op == AIR_V128_LANE_RR && f->v[i].aux == lane) return 1;
  return 0;
}

static int has_legacy_mem_vec(const AirFunction *f) {
  return has_op(f, AIR_V128_LANE_MEM) || has_op(f, AIR_V256_LANE_MEM) ||
         has_op(f, AIR_V128_BIN_MEM) || has_op(f, AIR_V128_FMA_ACCUM_MEM);
}

#if defined(__linux__) && defined(__x86_64__)
static void *map_exec(const AirMachineCode *mc) {
  void *p = mmap(NULL, mc->size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, mc->bytes, mc->size);
  assert(mprotect(p, mc->size, PROT_READ | PROT_EXEC) == 0);
  return p;
}
#endif

typedef struct {
  AirFunction f;
  AirValue v[256];
  AirBlock b[16];
  AirVar vars[16];
  uint8_t pf64[8];
} FnBuf;

static unsigned emit_v(FnBuf *x, AirValue v) {
  assert(x->f.nv < 256);
  unsigned id = x->f.nv++;
  x->v[id] = v;
  return id;
}

/* 1. stb-style u8 -> f32 widening + scale counted loop:
 *    for (i = 0; i < n; ++i) dst[i] = (float)src[i] * scale; */
static void build_u8_to_f32_scale(FnBuf *x, int is_signed, unsigned src_w) {
  memset(x, 0, sizeof *x);
  x->f.v = x->v; x->f.vcap = 256;
  x->f.block = x->b; x->f.bcap = 16;
  x->f.vars = x->vars; x->f.varcap = 16;
  x->f.param_f64 = x->pf64;
  x->f.argc = 4; /* dst, src, n, scale(f32) */
  x->pf64[3] = 1; /* F32 in XMM0/V0 */
  x->f.nvars = 5;
  x->vars[0] = (AirVar){.type = AIR_U64, .uses = 2}; /* dst */
  x->vars[1] = (AirVar){.type = AIR_U64, .uses = 2}; /* src */
  x->vars[2] = (AirVar){.type = AIR_U64, .uses = 2}; /* n */
  x->vars[3] = (AirVar){.type = AIR_F32, .uses = 2}; /* scale */
  x->vars[4] = (AirVar){.type = AIR_U64, .uses = 2}; /* i */
  x->f.loop_vectorize = 1;
  x->f.is_aot = 1;

  /* b0: preheader */
  unsigned s0 = x->f.nv;
  unsigned a0 = emit_v(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned a1 = emit_v(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1});
  unsigned a2 = emit_v(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 2});
  unsigned a3 = emit_v(x, (AirValue){.op = AIR_ARG, .type = AIR_F32, .imm = 3});
  unsigned z0 = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = a0, .imm = 0});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = a1, .imm = 1});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = a2, .imm = 2});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_F32, .a = a3, .imm = 3});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = z0, .imm = 4});
  x->b[0] = (AirBlock){.start = s0, .end = x->f.nv, .exit = AIR_JMP, .target = 1};

  /* b1: header (i < n) */
  unsigned s1 = x->f.nv;
  unsigned hi = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 4});
  unsigned hn = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 2});
  unsigned cmp = emit_v(x, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                      .a = hi, .b = hn, .aux = AIR_CC_ULT});
  x->b[1] = (AirBlock){.start = s1, .end = x->f.nv, .exit = AIR_JNZ,
                       .result = cmp, .target = 2};
  air_block_set_jnz_false(&x->b[1], 4);

  /* b2: body */
  unsigned s2 = x->f.nv;
  unsigned bi = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 4});
  unsigned bd = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0});
  unsigned bs = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 1});
  unsigned bsc = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_F32, .imm = 3});
  unsigned src_off = bi;
  if (src_w > 1u) {
    unsigned sh = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                       .imm = src_w == 2u ? 1u : 2u});
    src_off = emit_v(x, (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = bi, .b = sh});
  }
  unsigned saddr = emit_v(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = bs, .b = src_off});
  AirType lt = is_signed ? AIR_I64 : AIR_U64;
  unsigned ld = emit_v(x, (AirValue){.op = AIR_LOAD, .type = lt, .a = saddr,
                                     .aux = (int)(src_w | (is_signed ? 16u : 0u))});
  unsigned flt = emit_v(x, (AirValue){.op = is_signed ? AIR_I2F : AIR_U2F,
                                      .type = AIR_F32, .a = ld});
  unsigned prod = emit_v(x, (AirValue){.op = AIR_FMUL, .type = AIR_F32, .a = flt, .b = bsc});
  unsigned c2 = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 2});
  unsigned doff = emit_v(x, (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = bi, .b = c2});
  unsigned daddr = emit_v(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = bd, .b = doff});
  emit_v(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = daddr, .b = prod, .aux = 32 | 4});
  x->b[2] = (AirBlock){.start = s2, .end = x->f.nv, .exit = AIR_JMP, .target = 3};

  /* b3: latch */
  unsigned s3 = x->f.nv;
  unsigned li = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 4});
  unsigned c1 = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1});
  unsigned ni = emit_v(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = li, .b = c1});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = ni, .imm = 4});
  x->b[3] = (AirBlock){.start = s3, .end = x->f.nv, .exit = AIR_JMP, .target = 1};

  /* b4: exit */
  unsigned s4 = x->f.nv;
  unsigned rv = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0});
  x->b[4] = (AirBlock){.start = s4, .end = x->f.nv, .exit = AIR_RET, .result = rv};
  x->f.nb = 5;
  assert(air_valid(&x->f));
}

static void test_u8_to_f32(void) {
  FnBuf x;
  build_u8_to_f32_scale(&x, 0, 1);

  /* x64 SSE2 (16B): must emit register-SSA widening load + I32_TO_F32, zero *_MEM. */
  AirFunction w = {0};
  assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
  assert(air_valid(&w));
  assert(has_op(&w, AIR_V128_LOAD) && has_lane_rr(&w, AIR_LANE_I32_TO_F32));
  assert(!has_legacy_mem_vec(&w));
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &w, &mc));
#if defined(__linux__) && defined(__x86_64__)
  {
    void *fn = map_exec(&mc);
    typedef void (*FnU8)(float *, const uint8_t *, uint64_t, float);
    uint8_t src[65];
    float dst[65];
    for (unsigned i = 0; i < 65; ++i) src[i] = (uint8_t)((i * 37u + 13u) & 255u);
    for (unsigned n = 0; n <= 65; ++n) {
      memset(dst, 0, sizeof dst);
      ((FnU8)fn)(dst, src, n, 1.0f / 255.0f);
      for (unsigned i = 0; i < n; ++i) {
        float exp = (float)src[i] * (1.0f / 255.0f);
        assert(memcmp(&dst[i], &exp, 4) == 0);
      }
    }
    assert(munmap(fn, mc.size) == 0);
  }
#endif
  air_machine_code_dispose(&mc);
  air_vectorize_dispose(&x.f, &w);

  /* x64 AVX2 (32B): register-SSA widening load + I32_TO_F32, zero *_MEM. */
  x.f.use_avx = 1;
  x.f.march_explicit = 1;
  x.f.target_features = AIR_FEATURE_SSE4_1 | AIR_FEATURE_AVX2;
  assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV,
                                             AIR_CPU_SSE2 | AIR_CPU_SSE4_1 | AIR_CPU_AVX | AIR_CPU_AVX2));
  assert(air_valid(&w));
  assert(has_op(&w, AIR_V128_LOAD) && has_lane_rr(&w, AIR_LANE_I32_TO_F32));
  assert(!has_legacy_mem_vec(&w));
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &w, &mc));
#if defined(__linux__) && defined(__x86_64__)
  if (air_cpu_features() & AIR_CPU_AVX2) {
    void *fn = map_exec(&mc);
    typedef void (*FnU8)(float *, const uint8_t *, uint64_t, float);
    uint8_t src[65];
    float dst[65];
    for (unsigned i = 0; i < 65; ++i) src[i] = (uint8_t)((i * 53u + 7u) & 255u);
    for (unsigned n = 0; n <= 65; ++n) {
      memset(dst, 0, sizeof dst);
      ((FnU8)fn)(dst, src, n, 0.25f);
      for (unsigned i = 0; i < n; ++i) {
        float exp = (float)src[i] * 0.25f;
        assert(memcmp(&dst[i], &exp, 4) == 0);
      }
    }
    assert(munmap(fn, mc.size) == 0);
  }
#endif
  air_machine_code_dispose(&mc);
  air_vectorize_dispose(&x.f, &w);

  /* AArch64 NEON (16B): register-SSA widening load + I32_TO_F32, zero *_MEM. */
  build_u8_to_f32_scale(&x, 0, 1);
  assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_AARCH64, AIR_CPU_ASIMD));
  assert(air_valid(&w));
  assert(has_op(&w, AIR_V128_LOAD) && has_lane_rr(&w, AIR_LANE_I32_TO_F32));
  assert(!has_legacy_mem_vec(&w));
  assert(air_compile_copy(AIR_TARGET_AARCH64, &w, &mc));
  air_machine_code_dispose(&mc);
  air_vectorize_dispose(&x.f, &w);

  /* Signed i8 -> f32 and u16 -> f32 on x64 and AArch64. */
  for (unsigned cfg = 0; cfg < 2; ++cfg) {
    build_u8_to_f32_scale(&x, cfg == 0 ? 1 : 0, cfg == 0 ? 1u : 2u);
    assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
    assert(air_valid(&w) && has_lane_rr(&w, AIR_LANE_I32_TO_F32) && !has_legacy_mem_vec(&w));
    assert(air_compile_copy(AIR_TARGET_X64_SYSV, &w, &mc));
    air_machine_code_dispose(&mc);
    air_vectorize_dispose(&x.f, &w);

    assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_AARCH64, AIR_CPU_ASIMD));
    assert(air_valid(&w) && has_lane_rr(&w, AIR_LANE_I32_TO_F32) && !has_legacy_mem_vec(&w));
    assert(air_compile_copy(AIR_TARGET_AARCH64, &w, &mc));
    air_machine_code_dispose(&mc);
    air_vectorize_dispose(&x.f, &w);
  }
}

/* 2. xxhash-style 4-lane parallel integer accumulator loop (width = 4 or 8). */
static void build_xxh_lane4(FnBuf *x, unsigned width) {
  memset(x, 0, sizeof *x);
  x->f.v = x->v; x->f.vcap = 256;
  x->f.block = x->b; x->f.bcap = 16;
  x->f.vars = x->vars; x->f.varcap = 16;
  x->f.param_f64 = x->pf64;
  x->f.argc = 3; /* p, n4, seed */
  x->f.nvars = 7; /* p(0), n4(1), i(2), v0(3), v1(4), v2(5), v3(6) */
  for (unsigned k = 0; k < 7; ++k) x->vars[k] = (AirVar){.type = AIR_U64, .uses = 2};
  x->f.loop_vectorize = 1;
  x->f.is_aot = 1;

  uint64_t P1 = (width == 4u) ? 0x9E3779B1ULL : 0x9E3779B185EBCA87ULL;
  uint64_t P2 = (width == 4u) ? 0x85EBCA77ULL : 0xC2B2AE3D27D4EB4FULL;
  unsigned rot = (width == 4u) ? 13u : 31u;
  unsigned W = width * 8u;

  /* b0: preheader */
  unsigned s0 = x->f.nv;
  unsigned ap = emit_v(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned an = emit_v(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1});
  unsigned as = emit_v(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 2});
  unsigned z0 = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = ap, .imm = 0});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = an, .imm = 1});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = z0, .imm = 2});
  for (unsigned k = 0; k < 4; ++k) {
    unsigned ck = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = k + 1u});
    unsigned vk = emit_v(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = as, .b = ck});
    emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = vk, .imm = 3u + k});
  }
  x->b[0] = (AirBlock){.start = s0, .end = x->f.nv, .exit = AIR_JMP, .target = 1};

  /* b1: header */
  unsigned s1 = x->f.nv;
  unsigned hi = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 2});
  unsigned hn = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 1});
  unsigned cmp = emit_v(x, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                      .a = hi, .b = hn, .aux = AIR_CC_ULT});
  x->b[1] = (AirBlock){.start = s1, .end = x->f.nv, .exit = AIR_JNZ,
                       .result = cmp, .target = 2};
  air_block_set_jnz_false(&x->b[1], 4);

  /* b2: body */
  unsigned s2 = x->f.nv;
  unsigned bi = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 2});
  unsigned bp = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0});
  unsigned sh_s = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                       .imm = (width == 4u) ? 4u : 5u});
  unsigned off = emit_v(x, (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = bi, .b = sh_s});
  unsigned row = emit_v(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = bp, .b = off});
  unsigned cP1 = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = P1});
  unsigned cP2 = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = P2});
  unsigned cRL = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = rot});
  unsigned cRR = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = W - rot});
  for (unsigned k = 0; k < 4; ++k) {
    unsigned addr = row;
    if (k) {
      unsigned ck = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)k * width});
      addr = emit_v(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = row, .b = ck});
    }
    unsigned ld = emit_v(x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = addr, .aux = (int)width});
    unsigned m1 = emit_v(x, (AirValue){.op = AIR_MUL, .type = AIR_U64, .a = ld, .b = cP2});
    unsigned acc = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 3u + k});
    unsigned sum = emit_v(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = acc, .b = m1});
    if (width == 4u)
      sum = emit_v(x, (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = sum, .aux = 4});
    unsigned sl = emit_v(x, (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = sum, .b = cRL});
    if (width == 4u)
      sl = emit_v(x, (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = sl, .aux = 4});
    unsigned sr = emit_v(x, (AirValue){.op = AIR_SHR, .type = AIR_U64, .a = sum, .b = cRR});
    unsigned rr = emit_v(x, (AirValue){.op = AIR_OR, .type = AIR_U64, .a = sl, .b = sr});
    unsigned nv = emit_v(x, (AirValue){.op = AIR_MUL, .type = AIR_U64, .a = rr, .b = cP1});
    if (width == 4u)
      nv = emit_v(x, (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = nv, .aux = 4});
    emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = nv, .imm = 3u + k});
  }
  x->b[2] = (AirBlock){.start = s2, .end = x->f.nv, .exit = AIR_JMP, .target = 3};

  /* b3: latch */
  unsigned s3 = x->f.nv;
  unsigned li = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 2});
  unsigned c1 = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1});
  unsigned ni = emit_v(x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = li, .b = c1});
  emit_v(x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = ni, .imm = 2});
  x->b[3] = (AirBlock){.start = s3, .end = x->f.nv, .exit = AIR_JMP, .target = 1};

  /* b4: exit: return v0 ^ v1 ^ v2 ^ v3 */
  unsigned s4 = x->f.nv;
  unsigned r0 = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 3});
  unsigned r1 = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 4});
  unsigned r2 = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 5});
  unsigned r3 = emit_v(x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 6});
  unsigned x01 = emit_v(x, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = r0, .b = r1});
  unsigned x23 = emit_v(x, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = r2, .b = r3});
  unsigned res = emit_v(x, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = x01, .b = x23});
  x->b[4] = (AirBlock){.start = s4, .end = x->f.nv, .exit = AIR_RET, .result = res};
  x->f.nb = 5;
  assert(air_valid(&x->f));
}

static uint32_t ref_xxh32(const uint32_t *p, uint64_t n4, uint32_t seed) {
  uint32_t v[4] = {seed + 1u, seed + 2u, seed + 3u, seed + 4u};
  for (uint64_t i = 0; i < n4; ++i)
    for (unsigned k = 0; k < 4; ++k) {
      uint32_t t = v[k] + p[i * 4 + k] * 0x85EBCA77u;
      v[k] = ((t << 13) | (t >> 19)) * 0x9E3779B1u;
    }
  return v[0] ^ v[1] ^ v[2] ^ v[3];
}

static uint64_t ref_xxh64(const uint64_t *p, uint64_t n4, uint64_t seed) {
  uint64_t v[4] = {seed + 1u, seed + 2u, seed + 3u, seed + 4u};
  for (uint64_t i = 0; i < n4; ++i)
    for (unsigned k = 0; k < 4; ++k) {
      uint64_t t = v[k] + p[i * 4 + k] * 0xC2B2AE3D27D4EB4FULL;
      v[k] = ((t << 31) | (t >> 33)) * 0x9E3779B185EBCA87ULL;
    }
  return v[0] ^ v[1] ^ v[2] ^ v[3];
}

static void test_xxhash_lane4(void) {
  uint32_t b32[132];
  uint64_t b64[132];
  for (unsigned i = 0; i < 132; ++i) {
    b32[i] = (uint32_t)(i * 2654435761u ^ 0xdeadbeefu);
    b64[i] = ((uint64_t)b32[i] << 32) | (b32[i] ^ 0x13579bdfu);
  }
  for (unsigned wi = 0; wi < 2; ++wi) {
    unsigned width = wi ? 8u : 4u;
    FnBuf x;
    build_xxh_lane4(&x, width);
    AirFunction w = {0};
    AirMachineCode mc = {0};

    /* x64 SSE2 */
    assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
    assert(air_valid(&w));
    assert(has_lane_rr(&w, AIR_LANE_ROTL) && has_lane_rr(&w, AIR_LANE_MUL) && !has_legacy_mem_vec(&w));
    assert(air_compile_copy(AIR_TARGET_X64_SYSV, &w, &mc));
#if defined(__linux__) && defined(__x86_64__)
    {
      void *fn = map_exec(&mc);
      typedef uint64_t (*FnXxh)(const void *, uint64_t, uint64_t);
      for (uint64_t n = 0; n <= 33; ++n) {
        if (width == 4u)
          assert((uint32_t)((FnXxh)fn)(b32, n, 0x12345678u) == ref_xxh32(b32, n, 0x12345678u));
        else
          assert(((FnXxh)fn)(b64, n, 0x123456789abcdef0ULL) == ref_xxh64(b64, n, 0x123456789abcdef0ULL));
      }
      assert(munmap(fn, mc.size) == 0);
    }
#endif
    air_machine_code_dispose(&mc);
    air_vectorize_dispose(&x.f, &w);

    /* x64 AVX2 (32B for width==8) */
    x.f.use_avx = 1;
    x.f.march_explicit = 1;
    x.f.target_features = AIR_FEATURE_SSE4_1 | AIR_FEATURE_AVX2;
    assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV,
                                               AIR_CPU_SSE2 | AIR_CPU_SSE4_1 | AIR_CPU_AVX | AIR_CPU_AVX2));
    assert(air_valid(&w) && has_lane_rr(&w, AIR_LANE_ROTL) && !has_legacy_mem_vec(&w));
    assert(air_compile_copy(AIR_TARGET_X64_SYSV, &w, &mc));
#if defined(__linux__) && defined(__x86_64__)
    if (air_cpu_features() & AIR_CPU_AVX2) {
      void *fn = map_exec(&mc);
      typedef uint64_t (*FnXxh)(const void *, uint64_t, uint64_t);
      for (uint64_t n = 0; n <= 33; ++n) {
        if (width == 4u)
          assert((uint32_t)((FnXxh)fn)(b32, n, 0x87654321u) == ref_xxh32(b32, n, 0x87654321u));
        else
          assert(((FnXxh)fn)(b64, n, 0xfedcba9876543210ULL) == ref_xxh64(b64, n, 0xfedcba9876543210ULL));
      }
      assert(munmap(fn, mc.size) == 0);
    }
#endif
    air_machine_code_dispose(&mc);
    air_vectorize_dispose(&x.f, &w);

    /* AArch64 NEON */
    build_xxh_lane4(&x, width);
    assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_AARCH64, AIR_CPU_ASIMD));
    assert(air_valid(&w) && has_lane_rr(&w, AIR_LANE_ROTL) && !has_legacy_mem_vec(&w));
    assert(air_compile_copy(AIR_TARGET_AARCH64, &w, &mc));
    air_machine_code_dispose(&mc);
    air_vectorize_dispose(&x.f, &w);
  }
}

/* 3. kissfft-style 2x radix-2 complex f32 butterfly SLP on private frame arrays. */
static void build_kissfft_bfly_frame(FnBuf *x, int shared_tw) {
  memset(x, 0, sizeof *x);
  x->f.v = x->v; x->f.vcap = 256;
  x->f.block = x->b; x->f.bcap = 16;
  x->f.param_f64 = x->pf64;
  x->f.argc = 2; /* in_buf (48B: a[2], b[2], w[2]), out_buf (32B: a'[2], b'[2]) */
  x->f.frame_size = 64;
  x->f.loop_vectorize = 1;
  x->f.is_aot = 1;

  /* Frame layout: a at -64 (16B), b at -48 (16B), w at -32 (16B). */
  unsigned in_p = emit_v(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  unsigned out_p = emit_v(x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1});
  unsigned fr = emit_v(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                     .imm = (uint64_t)(int64_t)-64});
  emit_v(x, (AirValue){.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = fr, .b = in_p, .imm = 48});
  for (int k = 0; k < 2; ++k) {
    int64_t ao = -64 + k * 8, bo = -48 + k * 8, wo = shared_tw ? -32 : (-32 + k * 8);
    unsigned ar_p = emit_v(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)ao});
    unsigned ai_p = emit_v(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(ao + 4)});
    unsigned br_p = emit_v(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)bo});
    unsigned bi_p = emit_v(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(bo + 4)});
    unsigned wr_p = emit_v(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)wo});
    unsigned wi_p = emit_v(x, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)(wo + 4)});
    unsigned ar = emit_v(x, (AirValue){.op = AIR_LOAD, .type = AIR_F32, .a = ar_p, .aux = 32 | 4});
    unsigned ai = emit_v(x, (AirValue){.op = AIR_LOAD, .type = AIR_F32, .a = ai_p, .aux = 32 | 4});
    unsigned br = emit_v(x, (AirValue){.op = AIR_LOAD, .type = AIR_F32, .a = br_p, .aux = 32 | 4});
    unsigned bi = emit_v(x, (AirValue){.op = AIR_LOAD, .type = AIR_F32, .a = bi_p, .aux = 32 | 4});
    unsigned wr = emit_v(x, (AirValue){.op = AIR_LOAD, .type = AIR_F32, .a = wr_p, .aux = 32 | 4});
    unsigned wi = emit_v(x, (AirValue){.op = AIR_LOAD, .type = AIR_F32, .a = wi_p, .aux = 32 | 4});
    unsigned m0 = emit_v(x, (AirValue){.op = AIR_FMUL, .type = AIR_F32, .a = br, .b = wr});
    unsigned m1 = emit_v(x, (AirValue){.op = AIR_FMUL, .type = AIR_F32, .a = bi, .b = wi});
    unsigned tr = emit_v(x, (AirValue){.op = AIR_FSUB, .type = AIR_F32, .a = m0, .b = m1});
    unsigned m2 = emit_v(x, (AirValue){.op = AIR_FMUL, .type = AIR_F32, .a = br, .b = wi});
    unsigned m3 = emit_v(x, (AirValue){.op = AIR_FMUL, .type = AIR_F32, .a = bi, .b = wr});
    unsigned ti = emit_v(x, (AirValue){.op = AIR_FADD, .type = AIR_F32, .a = m2, .b = m3});
    unsigned sr = emit_v(x, (AirValue){.op = AIR_FSUB, .type = AIR_F32, .a = ar, .b = tr});
    unsigned si = emit_v(x, (AirValue){.op = AIR_FSUB, .type = AIR_F32, .a = ai, .b = ti});
    unsigned adr = emit_v(x, (AirValue){.op = AIR_FADD, .type = AIR_F32, .a = ar, .b = tr});
    unsigned adi = emit_v(x, (AirValue){.op = AIR_FADD, .type = AIR_F32, .a = ai, .b = ti});
    emit_v(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = br_p, .b = sr, .aux = 32 | 4});
    emit_v(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = bi_p, .b = si, .aux = 32 | 4});
    emit_v(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = ar_p, .b = adr, .aux = 32 | 4});
    emit_v(x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = ai_p, .b = adi, .aux = 32 | 4});
  }
  emit_v(x, (AirValue){.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = out_p, .b = fr, .imm = 32});
  unsigned rv = emit_v(x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0});
  x->b[0] = (AirBlock){.start = 0, .end = x->f.nv, .exit = AIR_RET, .result = rv};
  x->f.nb = 1;
  assert(air_valid(&x->f));
}

static void test_kissfft_slp(void) {
  for (int shared_tw = 0; shared_tw < 2; ++shared_tw) {
    FnBuf x;
    build_kissfft_bfly_frame(&x, shared_tw);
    AirFunction packed = {0};
    assert(air_slp_f32_pack(&x.f, &packed, AIR_TARGET_X64_SYSV));
    assert(air_valid(&packed));
    assert(has_lane_rr(&packed, AIR_LANE_SHUFFLE) && has_lane_rr(&packed, AIR_LANE_FMUL) &&
           has_lane_rr(&packed, AIR_LANE_XOR) && !has_legacy_mem_vec(&packed));
    AirMachineCode mc = {0};
    assert(air_compile_copy(AIR_TARGET_X64_SYSV, &packed, &mc));
#if defined(__linux__) && defined(__x86_64__)
    {
      void *fn = map_exec(&mc);
      typedef void (*FnBfly)(const float *, float *);
      float in[12] = {1.5f, -2.25f, 3.0f, 4.5f, -0.5f, 1.25f, 2.0f, -1.5f,
                      0.75f, -0.5f, -0.25f, 0.875f};
      float out[8] = {0};
      ((FnBfly)fn)(in, out);
      for (int k = 0; k < 2; ++k) {
        float ar = in[k * 2], ai = in[k * 2 + 1];
        float br = in[4 + k * 2], bi = in[4 + k * 2 + 1];
        float wr = shared_tw ? in[8] : in[8 + k * 2];
        float wi = shared_tw ? in[9] : in[9 + k * 2];
        float tr = br * wr - bi * wi, ti = br * wi + bi * wr;
        float e_ar = ar + tr, e_ai = ai + ti, e_br = ar - tr, e_bi = ai - ti;
        assert(memcmp(&out[k * 2], &e_ar, 4) == 0);
        assert(memcmp(&out[k * 2 + 1], &e_ai, 4) == 0);
        assert(memcmp(&out[4 + k * 2], &e_br, 4) == 0);
        assert(memcmp(&out[4 + k * 2 + 1], &e_bi, 4) == 0);
      }
      assert(munmap(fn, mc.size) == 0);
    }
#endif
    air_machine_code_dispose(&mc);
    if (packed.vars != x.f.vars) free(packed.vars);
    free(packed.v); free(packed.block);

    /* AArch64 NEON */
    assert(air_slp_f32_pack(&x.f, &packed, AIR_TARGET_AARCH64));
    assert(air_valid(&packed));
    assert(has_lane_rr(&packed, AIR_LANE_SHUFFLE) && !has_legacy_mem_vec(&packed));
    assert(air_compile_copy(AIR_TARGET_AARCH64, &packed, &mc));
    air_machine_code_dispose(&mc);
    if (packed.vars != x.f.vars) free(packed.vars);
    free(packed.v); free(packed.block);
  }
}

/* 4. Negative control: Wasm SIMD128 stays on legacy *_MEM path cleanly. */
static void test_wasm_legacy_fallback(void) {
  FnBuf x;
  memset(&x, 0, sizeof x);
  x.f.v = x.v; x.f.vcap = 256;
  x.f.block = x.b; x.f.bcap = 16;
  x.f.vars = x.vars; x.f.varcap = 16;
  x.f.param_f64 = x.pf64;
  x.f.argc = 4;
  x.f.nvars = 5;
  for (unsigned k = 0; k < 5; ++k) x.vars[k] = (AirVar){.type = AIR_U64, .uses = 2};
  x.f.loop_vectorize = 1;
  x.f.is_aot = 1;
  unsigned s0 = x.f.nv;
  for (unsigned k = 0; k < 4; ++k) {
    unsigned a = emit_v(&x, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = k});
    emit_v(&x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = a, .imm = k});
  }
  unsigned z = emit_v(&x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0});
  emit_v(&x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = z, .imm = 4});
  x.b[0] = (AirBlock){.start = s0, .end = x.f.nv, .exit = AIR_JMP, .target = 1};
  unsigned s1 = x.f.nv;
  unsigned hi = emit_v(&x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 4});
  unsigned hn = emit_v(&x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 3});
  unsigned cmp = emit_v(&x, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = hi, .b = hn, .aux = AIR_CC_ULT});
  x.b[1] = (AirBlock){.start = s1, .end = x.f.nv, .exit = AIR_JNZ, .result = cmp, .target = 2};
  air_block_set_jnz_false(&x.b[1], 4);
  unsigned s2 = x.f.nv;
  unsigned bi = emit_v(&x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 4});
  unsigned c2 = emit_v(&x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 2});
  unsigned off = emit_v(&x, (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = bi, .b = c2});
  unsigned p0 = emit_v(&x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0});
  unsigned p1 = emit_v(&x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 1});
  unsigned p2 = emit_v(&x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 2});
  unsigned a0 = emit_v(&x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = p0, .b = off});
  unsigned a1 = emit_v(&x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = p1, .b = off});
  unsigned a2 = emit_v(&x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = p2, .b = off});
  unsigned l1 = emit_v(&x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = a1, .aux = 4});
  unsigned l2 = emit_v(&x, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = a2, .aux = 4});
  unsigned sm = emit_v(&x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = l1, .b = l2});
  emit_v(&x, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = a0, .b = sm, .aux = 4});
  x.b[2] = (AirBlock){.start = s2, .end = x.f.nv, .exit = AIR_JMP, .target = 3};
  unsigned s3 = x.f.nv;
  unsigned li = emit_v(&x, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 4});
  unsigned c1 = emit_v(&x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1});
  unsigned ni = emit_v(&x, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = li, .b = c1});
  emit_v(&x, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = ni, .imm = 4});
  x.b[3] = (AirBlock){.start = s3, .end = x.f.nv, .exit = AIR_JMP, .target = 1};
  unsigned s4 = x.f.nv;
  unsigned rv = emit_v(&x, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0});
  x.b[4] = (AirBlock){.start = s4, .end = x.f.nv, .exit = AIR_RET, .result = rv};
  x.f.nb = 5;
  assert(air_valid(&x.f));

  AirFunction w = {0};
  assert(air_vectorize_counted_loop(&x.f, &w, AIR_TARGET_WASM64));
  assert(air_valid(&w));
  assert(has_legacy_mem_vec(&w) && !has_op(&w, AIR_V128_LANE_RR));
  air_vectorize_dispose(&x.f, &w);
}

int main(void) {
  test_u8_to_f32();
  test_xxhash_lane4();
  test_kissfft_slp();
  test_wasm_legacy_fallback();
  puts("vplan/slp AIR_SVEC register-SSA tests passed");
  return 0;
}
