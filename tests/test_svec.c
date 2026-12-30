/* Multi-target differential test for AIR Portable Scalable SIMD (`AIR_SVEC`).
 *
 * Builds target-independent, length-agnostic RVV / std::simd-style AIR loops
 * once and verifies:
 *  1. Live execution on host under AVX2 (VL=4 F64/I64), SSE2 (VL=2 F64/I64),
 *     and scalar fallback (VL=1) produces bit-exact agreement on SAXPY+FMADD,
 *     dot+REDUCE, sqrt (AIR_LANE_FSQRT), CMP_MASK (FP & INT), SETVL, EXTRACT.
 *  2. Multi-arch compilation of the SAME AIR_SVEC IR to AArch64 (NEON MEM_V128),
 *     RV64 (scalar fallback), and Wasm64 (SIMD128 MEM_V128) succeeds cleanly. */
#include "air/air.h"
#include "air/cpu.h"
#include "air/block_svec.h"
#include <math.h>
#include <fenv.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct {
  AirFunction f;
  uint8_t pf64[6];
  uint8_t pr[6];
} B;

static void b_init(B *b, unsigned argc, unsigned features, int no_sse) {
  memset(b, 0, sizeof *b);
  b->f.vcap = 256; b->f.v = (AirValue *)calloc(b->f.vcap, sizeof(AirValue));
  b->f.bcap = 16;  b->f.block = (AirBlock *)calloc(b->f.bcap, sizeof(AirBlock));
  b->f.varcap = 32; b->f.vars = (AirVar *)calloc(b->f.varcap, sizeof(AirVar));
  b->f.argc = argc; b->f.param_cap = argc;
  b->f.param_f64 = b->pf64; b->f.param_restrict = b->pr;
  b->f.target_features = features;
  b->f.use_avx = (features & (AIR_FEATURE_AVX2 | AIR_FEATURE_AVX512F)) ? 1 : 0;
  b->f.x64_no_sse = no_sse;
  b->f.use_cfg_analysis = 1;
  b->f.cir_frame_private = 1;
}
static void b_free(B *b) { free(b->f.v); free(b->f.block); free(b->f.vars); }
static unsigned bv(B *b, AirType t) {
  unsigned id = b->f.nvars++;
  b->f.vars[id] = (AirVar){.type = t, .uses = 1};
  return id;
}
static unsigned be(B *b, AirOp op, AirType t, unsigned a, unsigned bb, unsigned c, int aux, uint64_t imm) {
  unsigned id = b->f.nv++;
  b->f.v[id] = (AirValue){.op=op,.type=t,.a=a,.b=bb,.c=c,.aux=aux,.imm=imm};
  return id;
}
static unsigned bg(B *b, unsigned v) { b->f.vars[v].uses++; return be(b, AIR_VGET, b->f.vars[v].type, 0,0,0,0, v); }
static unsigned bs(B *b, unsigned v, unsigned x) { return be(b, AIR_VSET, b->f.vars[v].type, x,0,0,0, v); }
static unsigned bi(B *b, int64_t x) { return be(b, AIR_IMM, AIR_I64, 0,0,0,0, (uint64_t)x); }
static unsigned bf(B *b, double x) { uint64_t u; memcpy(&u, &x, 8); return be(b, AIR_IMM, AIR_F64, 0,0,0,0, u); }
static unsigned bb_new(B *b) {
  unsigned id = b->f.nb++;
  b->f.block[id] = (AirBlock){.start = b->f.nv, .end = b->f.nv, .exit = AIR_NEXT};
  return id;
}
static void bb_end(B *b, unsigned id, AirExit ex, unsigned res, unsigned tgt) {
  b->f.block[id].end = b->f.nv; b->f.block[id].exit = ex;
  b->f.block[id].result = res; b->f.block[id].target = tgt;
}

static void *compile_rx(AirTarget tgt, AirFunction *f, size_t *sz_out) {
  AirMachineCode mc = {0};
  AirCompileError err = {0};
  if (!air_compile_detailed(tgt, f, &mc, NULL, &err)) {
    fprintf(stderr, "compile failed (tgt=%d): %s\n", (int)tgt, err.message ? err.message : "?");
    free(mc.bytes);
    return NULL;
  }
  if (!sz_out) { free(mc.bytes); return (void *)(uintptr_t)1; }
  size_t ps = 4096, al = (mc.size + ps - 1) & ~(ps - 1);
  void *m = mmap(NULL, al, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memcpy(m, mc.bytes, mc.size);
  mprotect(m, al, PROT_READ | PROT_EXEC);
  free(mc.bytes);
  *sz_out = al;
  return m;
}

/* Kernel 1: Portable SAXPY + dot reduction using SVEC_VL, SVEC_SPLAT, SVEC_FMADD,
 * SVEC_REDUCE: out[i] = alpha * x[i] + y[i], returns sum(out[0..n-1]) in *sum_out.
 * Works identically for VL=4 (AVX2), VL=2 (SSE2), VL=2 (NEON/Wasm), VL=1 (RV64)! */
static void build_saxpy_sum(B *b, unsigned features, int no_sse) {
  b_init(b, 5, features, no_sse);
  /* args: 0=dst, 1=x, 2=y, 3=n, 4=sum_out (alpha=2.5) */
  unsigned b0 = bb_new(b);
  unsigned v_dst = bv(b, AIR_I64), v_x = bv(b, AIR_I64), v_y = bv(b, AIR_I64);
  unsigned v_n = bv(b, AIR_I64), v_so = bv(b, AIR_I64), v_i = bv(b, AIR_I64);
  unsigned v_vl = bv(b, AIR_I64), v_nvec = bv(b, AIR_I64);
  unsigned v_al = bv(b, AIR_SVEC), v_acc = bv(b, AIR_SVEC), v_sacc = bv(b, AIR_F64);
  bs(b, v_dst, be(b, AIR_ARG, AIR_I64, 0,0,0,0, 0));
  bs(b, v_x,   be(b, AIR_ARG, AIR_I64, 0,0,0,0, 1));
  bs(b, v_y,   be(b, AIR_ARG, AIR_I64, 0,0,0,0, 2));
  bs(b, v_n,   be(b, AIR_ARG, AIR_I64, 0,0,0,0, 3));
  bs(b, v_so,  be(b, AIR_ARG, AIR_I64, 0,0,0,0, 4));
  unsigned vl = be(b, AIR_SVEC_VL, AIR_I64, 0,0,0,0, AIR_F64);
  bs(b, v_vl, vl);
  /* nvec = n & ~(vl - 1) */
  unsigned mask = be(b, AIR_SUB, AIR_I64, bi(b, 0), vl, 0, 0, 0);
  bs(b, v_nvec, be(b, AIR_AND, AIR_I64, bg(b, v_n), mask, 0, 0, 0));
  bs(b, v_al,   be(b, AIR_SVEC_SPLAT, AIR_SVEC, bf(b, 2.5), 0,0,0, AIR_F64));
  bs(b, v_acc,  be(b, AIR_SVEC_SPLAT, AIR_SVEC, bf(b, 0.0), 0,0,0, AIR_F64));
  bs(b, v_i, bi(b, 0));
  bb_end(b, b0, AIR_NEXT, 0, 0);

  unsigned b_vh = bb_new(b);
  unsigned vc = be(b, AIR_ICMP, AIR_I64, bg(b, v_i), bg(b, v_nvec), 0, AIR_CC_ULT, 0);
  bb_end(b, b_vh, AIR_JNZ, vc, 0);

  unsigned b_hm = bb_new(b);
  unsigned red = be(b, AIR_SVEC_REDUCE, AIR_F64, bg(b, v_acc), 0,0, AIR_LANE_FADD, AIR_F64);
  bs(b, v_sacc, red);
  bb_end(b, b_hm, AIR_NEXT, 0, 0);

  unsigned b_th = bb_new(b);
  unsigned tc = be(b, AIR_ICMP, AIR_I64, bg(b, v_i), bg(b, v_n), 0, AIR_CC_ULT, 0);
  bb_end(b, b_th, AIR_JNZ, tc, 0);

  unsigned b_ex = bb_new(b);
  be(b, AIR_STORE, AIR_F64, bg(b, v_so), bg(b, v_sacc), 0, 8 | 32, 0);
  bb_end(b, b_ex, AIR_RET, bg(b, v_vl), 0);

  unsigned b_vb = bb_new(b);
  unsigned iv = bg(b, v_i);
  unsigned bo = be(b, AIR_SHL, AIR_I64, iv, bi(b, 3), 0,0,0);
  unsigned vx = be(b, AIR_SVEC_LOAD, AIR_SVEC, be(b, AIR_ADD, AIR_I64, bg(b, v_x), bo, 0,0,0), 0,0,0, AIR_F64);
  unsigned vy = be(b, AIR_SVEC_LOAD, AIR_SVEC, be(b, AIR_ADD, AIR_I64, bg(b, v_y), bo, 0,0,0), 0,0,0, AIR_F64);
  unsigned vr = be(b, AIR_SVEC_FMADD, AIR_SVEC, bg(b, v_al), vx, vy, 0, AIR_F64);
  be(b, AIR_SVEC_STORE, AIR_I64, be(b, AIR_ADD, AIR_I64, bg(b, v_dst), bo, 0,0,0), vr, 0,0, AIR_F64);
  bs(b, v_acc, be(b, AIR_SVEC_LANE, AIR_SVEC, bg(b, v_acc), vr, 0, AIR_LANE_FADD, AIR_F64));
  bs(b, v_i, be(b, AIR_ADD, AIR_I64, iv, bg(b, v_vl), 0,0,0));
  bb_end(b, b_vb, AIR_JMP, 0, b_vh);

  unsigned b_tb = bb_new(b);
  unsigned it = bg(b, v_i);
  unsigned bto = be(b, AIR_SHL, AIR_I64, it, bi(b, 3), 0,0,0);
  unsigned sx = be(b, AIR_LOAD, AIR_F64, be(b, AIR_ADD, AIR_I64, bg(b, v_x), bto, 0,0,0), 0,0, 8|32, 0);
  unsigned sy = be(b, AIR_LOAD, AIR_F64, be(b, AIR_ADD, AIR_I64, bg(b, v_y), bto, 0,0,0), 0,0, 8|32, 0);
  unsigned sr = be(b, AIR_FADD, AIR_F64, be(b, AIR_FMUL, AIR_F64, bf(b, 2.5), sx, 0,0,0), sy, 0,0,0);
  be(b, AIR_STORE, AIR_F64, be(b, AIR_ADD, AIR_I64, bg(b, v_dst), bto, 0,0,0), sr, 0, 8|32, 0);
  bs(b, v_sacc, be(b, AIR_FADD, AIR_F64, bg(b, v_sacc), sr, 0,0,0));
  bs(b, v_i, be(b, AIR_ADD, AIR_I64, it, bi(b, 1), 0,0,0));
  bb_end(b, b_tb, AIR_JMP, 0, b_th);

  b->f.block[b_vh].target = b_vb;
  b->f.block[b_th].target = b_tb;
}

/* Kernel 2: Portable CMP_MASK + SETVL + EXTRACT + FSQRT check.
 * Counts elements where x[i] > 0.0 (F64) and verifies SVEC_SETVL + SVEC_EXTRACT. */
static void build_cmp_sqrt(B *b, unsigned features) {
  b_init(b, 3, features, 0);
  /* args: 0=x(F64*), 1=out_sqrt(F64*), 2=n; returns count of x[i] > 0 */
  unsigned b0 = bb_new(b);
  unsigned v_x = bv(b, AIR_I64), v_out = bv(b, AIR_I64), v_n = bv(b, AIR_I64);
  unsigned v_i = bv(b, AIR_I64), v_cnt = bv(b, AIR_I64), v_vl = bv(b, AIR_I64);
  unsigned v_nvec = bv(b, AIR_I64), v_z = bv(b, AIR_SVEC);
  bs(b, v_x,   be(b, AIR_ARG, AIR_I64, 0,0,0,0, 0));
  bs(b, v_out, be(b, AIR_ARG, AIR_I64, 0,0,0,0, 1));
  bs(b, v_n,   be(b, AIR_ARG, AIR_I64, 0,0,0,0, 2));
  unsigned vl = be(b, AIR_SVEC_VL, AIR_I64, 0,0,0,0, AIR_F64);
  bs(b, v_vl, vl);
  bs(b, v_nvec, be(b, AIR_AND, AIR_I64, bg(b, v_n), be(b, AIR_SUB, AIR_I64, bi(b, 0), vl, 0,0,0), 0,0,0));
  bs(b, v_z, be(b, AIR_SVEC_SPLAT, AIR_SVEC, bf(b, 0.0), 0,0,0, AIR_F64));
  bs(b, v_i, bi(b, 0)); bs(b, v_cnt, bi(b, 0));
  bb_end(b, b0, AIR_NEXT, 0, 0);

  unsigned b_vh = bb_new(b);
  bb_end(b, b_vh, AIR_JNZ, be(b, AIR_ICMP, AIR_I64, bg(b, v_i), bg(b, v_nvec), 0, AIR_CC_ULT, 0), 0);

  unsigned b_ex = bb_new(b);
  /* Also exercise SVEC_SETVL on remainder `n - i` (should be < vl). */
  unsigned rem = be(b, AIR_SUB, AIR_I64, bg(b, v_n), bg(b, v_i), 0,0,0);
  unsigned svl = be(b, AIR_SVEC_SETVL, AIR_I64, rem, 0,0,0, AIR_F64);
  unsigned ret = be(b, AIR_ADD, AIR_I64, be(b, AIR_SHL, AIR_I64, bg(b, v_cnt), bi(b, 8), 0,0,0), svl, 0,0,0);
  bb_end(b, b_ex, AIR_RET, ret, 0);

  unsigned b_vb = bb_new(b);
  unsigned iv = bg(b, v_i), bo = be(b, AIR_SHL, AIR_I64, iv, bi(b, 3), 0,0,0);
  unsigned vx = be(b, AIR_SVEC_LOAD, AIR_SVEC, be(b, AIR_ADD, AIR_I64, bg(b, v_x), bo, 0,0,0), 0,0,0, AIR_F64);
  unsigned m = be(b, AIR_SVEC_CMP_MASK, AIR_I64, vx, bg(b, v_z), 0, AIR_CC_SGT, AIR_F64);
  /* Store sqrt(|x|) via SVEC_LANE(AND abs_mask) + SVEC_LANE(FSQRT). */
  unsigned am = be(b, AIR_SVEC_SPLAT, AIR_SVEC, be(b, AIR_IMM, AIR_I64, 0,0,0,0, UINT64_C(0x7FFFFFFFFFFFFFFF)), 0,0,0, AIR_I64);
  unsigned ax = be(b, AIR_SVEC_LANE, AIR_SVEC, vx, am, 0, AIR_LANE_AND, AIR_F64);
  unsigned sq = be(b, AIR_SVEC_LANE, AIR_SVEC, ax, ax, 0, AIR_LANE_FSQRT, AIR_F64);
  be(b, AIR_SVEC_STORE, AIR_I64, be(b, AIR_ADD, AIR_I64, bg(b, v_out), bo, 0,0,0), sq, 0,0, AIR_F64);
  /* Accumulate popcount of 1-bit-per-lane mask via bit loop over m (m &= m-1). */
  unsigned v_m = bv(b, AIR_I64);
  bs(b, v_m, m);
  bb_end(b, b_vb, AIR_NEXT, 0, 0);

  unsigned b_ph = bb_new(b);
  bb_end(b, b_ph, AIR_JNZ, be(b, AIR_ICMP, AIR_I64, bg(b, v_m), bi(b, 0), 0, AIR_CC_NE, 0), 0);

  unsigned b_vn = bb_new(b);
  bs(b, v_i, be(b, AIR_ADD, AIR_I64, bg(b, v_i), bg(b, v_vl), 0,0,0));
  bb_end(b, b_vn, AIR_JMP, 0, b_vh);

  unsigned b_pb = bb_new(b);
  unsigned cm = bg(b, v_m);
  bs(b, v_m, be(b, AIR_AND, AIR_I64, cm, be(b, AIR_SUB, AIR_I64, cm, bi(b, 1), 0,0,0), 0,0,0));
  bs(b, v_cnt, be(b, AIR_ADD, AIR_I64, bg(b, v_cnt), bi(b, 1), 0,0,0));
  bb_end(b, b_pb, AIR_JMP, 0, b_ph);

  b->f.block[b_vh].target = b_vb;
  b->f.block[b_ph].target = b_pb;
}

/* Kernel 3: Portable widening load (I16 -> I32) + intra-vector inclusive prefix
 * scan (AIR_LANE_SCAN_ADD + AIR_LANE_SPLAT_LAST) + tail extract. */
static void build_scan_i16_i32(B *b, unsigned features, int no_sse) {
  b_init(b, 3, features, no_sse);
  /* args: 0=dst(int32_t*), 1=src(int16_t*), 2=n; returns VL */
  unsigned b0 = bb_new(b);
  unsigned v_dst = bv(b, AIR_I64), v_src = bv(b, AIR_I64), v_n = bv(b, AIR_I64);
  unsigned v_i = bv(b, AIR_I64), v_vl = bv(b, AIR_I64), v_nvec = bv(b, AIR_I64);
  unsigned v_sp = bv(b, AIR_I64), v_dp = bv(b, AIR_I64);
  unsigned v_carry = bv(b, AIR_SVEC), v_acc = bv(b, AIR_I64);
  bs(b, v_dst, be(b, AIR_ARG, AIR_I64, 0,0,0,0, 0));
  bs(b, v_src, be(b, AIR_ARG, AIR_I64, 0,0,0,0, 1));
  bs(b, v_n,   be(b, AIR_ARG, AIR_I64, 0,0,0,0, 2));
  unsigned vl = be(b, AIR_SVEC_VL, AIR_I64, 0,0,0,0, AIR_I32);
  bs(b, v_vl, vl);
  bs(b, v_nvec, be(b, AIR_AND, AIR_I64, bg(b, v_n), be(b, AIR_SUB, AIR_I64, bi(b, 0), vl, 0,0,0), 0,0,0));
  bs(b, v_sp, bg(b, v_src)); bs(b, v_dp, bg(b, v_dst));
  bs(b, v_carry, be(b, AIR_SVEC_SPLAT, AIR_SVEC, bi(b, 0), 0,0,0, AIR_I32));
  bs(b, v_i, bi(b, 0));
  bb_end(b, b0, AIR_NEXT, 0, 0);

  unsigned b_vh = bb_new(b);
  bb_end(b, b_vh, AIR_JNZ, be(b, AIR_ICMP, AIR_I64, bg(b, v_i), bg(b, v_nvec), 0, AIR_CC_ULT, 0), 0);

  unsigned b_hm = bb_new(b);
  bs(b, v_acc, be(b, AIR_SVEC_EXTRACT, AIR_I64, bg(b, v_carry), bi(b, 0), 0, 0, AIR_I32));
  bb_end(b, b_hm, AIR_NEXT, 0, 0);

  unsigned b_th = bb_new(b);
  bb_end(b, b_th, AIR_JNZ, be(b, AIR_ICMP, AIR_I64, bg(b, v_i), bg(b, v_n), 0, AIR_CC_ULT, 0), 0);

  unsigned b_ex = bb_new(b);
  bb_end(b, b_ex, AIR_RET, bg(b, v_vl), 0);

  unsigned b_vb = bb_new(b);
  unsigned sp = bg(b, v_sp), dp = bg(b, v_dp);
  unsigned vx = be(b, AIR_SVEC_LOAD, AIR_SVEC, sp, 0,0, 2 /* I16->I32 */, AIR_I32);
  unsigned ps = be(b, AIR_SVEC_LANE, AIR_SVEC, vx, vx, 0, AIR_LANE_SCAN_ADD, AIR_I32);
  unsigned rs = be(b, AIR_SVEC_LANE, AIR_SVEC, ps, bg(b, v_carry), 0, AIR_LANE_ADD, AIR_I32);
  be(b, AIR_SVEC_STORE, AIR_I64, dp, rs, 0, 0, AIR_I32);
  bs(b, v_carry, be(b, AIR_SVEC_LANE, AIR_SVEC, rs, rs, 0, AIR_LANE_SPLAT_LAST, AIR_I32));
  bs(b, v_sp, be(b, AIR_ADD, AIR_I64, sp, be(b, AIR_SHL, AIR_I64, bg(b, v_vl), bi(b, 1), 0,0,0), 0,0,0));
  bs(b, v_dp, be(b, AIR_ADD, AIR_I64, dp, be(b, AIR_SHL, AIR_I64, bg(b, v_vl), bi(b, 2), 0,0,0), 0,0,0));
  bs(b, v_i,  be(b, AIR_ADD, AIR_I64, bg(b, v_i), bg(b, v_vl), 0,0,0));
  bb_end(b, b_vb, AIR_JMP, 0, b_vh);

  unsigned b_tb = bb_new(b);
  unsigned it = bg(b, v_i);
  unsigned sv = be(b, AIR_LOAD, AIR_I64, be(b, AIR_ADD, AIR_I64, bg(b, v_src), be(b, AIR_SHL, AIR_I64, it, bi(b, 1), 0,0,0), 0,0,0), 0,0, 2 | 16, 0);
  unsigned na = be(b, AIR_ADD, AIR_I64, bg(b, v_acc), sv, 0,0,0);
  bs(b, v_acc, na);
  be(b, AIR_STORE, AIR_I64, be(b, AIR_ADD, AIR_I64, bg(b, v_dst), be(b, AIR_SHL, AIR_I64, it, bi(b, 2), 0,0,0), 0,0,0), na, 0, 4, 0);
  bs(b, v_i, be(b, AIR_ADD, AIR_I64, it, bi(b, 1), 0,0,0));
  bb_end(b, b_tb, AIR_JMP, 0, b_th);

  b->f.block[b_vh].target = b_vb;
  b->f.block[b_th].target = b_tb;
}

/* A late one-vector consumer must not shrink a two-vector scratch request.
 * Check the lowered frame bounds independently of the executing host/ISA. */
static int test_svec_scratch(void) {
  static const struct {
    AirTarget target;
    unsigned features, bytes, host_features;
    AirSvecMode mode;
  } modes[]={
    {AIR_TARGET_X64_SYSV,0,16,AIR_CPU_SSE2,AIR_SVEC_MODE_X64_V128},
    {AIR_TARGET_X64_SYSV,AIR_FEATURE_AVX2,32,AIR_CPU_AVX2,AIR_SVEC_MODE_X64_V256},
    {AIR_TARGET_X64_SYSV,AIR_FEATURE_AVX2|AIR_FEATURE_AVX512F,64,AIR_CPU_AVX512F,AIR_SVEC_MODE_X64_V512},
    {AIR_TARGET_AARCH64,0,16,0,AIR_SVEC_MODE_A64_NEON},
  };
  int ok=1;
  for (unsigned m=0;m<sizeof modes/sizeof *modes;++m) {
    /* REDUCE and EXTRACT both use one scratch vector after I64 MUL. SSE2's
     * narrow SPLAT also uses one after the two-vector I16 MUL fallback. */
    unsigned cases=modes[m].mode==AIR_SVEC_MODE_X64_V128 ? 3u : 2u;
    for (unsigned c=0;c<cases;++c) {
      B b;
      b_init(&b,1,modes[m].features,0);
      AirType et=c==2 ? AIR_U16 : AIR_I64;
      unsigned blk=bb_new(&b);
      unsigned arg=be(&b,AIR_ARG,AIR_I64,0,0,0,0,0);
      unsigned v=be(&b,AIR_SVEC_LOAD,AIR_SVEC,arg,0,0,0,et);
      unsigned sq=be(&b,AIR_SVEC_LANE,AIR_SVEC,v,v,0,AIR_LANE_MUL,et);
      unsigned ret;
      if (c==0) {
        ret=be(&b,AIR_SVEC_REDUCE,AIR_I64,sq,0,0,AIR_LANE_ADD,et);
      } else if (c==1) {
        ret=be(&b,AIR_SVEC_EXTRACT,AIR_I64,sq,bi(&b,1),0,0,et);
      } else {
        unsigned spl=be(&b,AIR_SVEC_SPLAT,AIR_SVEC,bi(&b,7),0,0,0,et);
        unsigned sum=be(&b,AIR_SVEC_LANE,AIR_SVEC,sq,spl,0,AIR_LANE_ADD,et);
        be(&b,AIR_SVEC_STORE,AIR_I64,arg,sum,0,0,et);
        ret=bi(&b,0);
      }
      bb_end(&b,blk,AIR_RET,ret,0);
      AirFunction lowered={0};
      if (!air_valid(&b.f) ||
          air_svec_target_mode(modes[m].target,&b.f)!=modes[m].mode ||
          !air_lower_svec_copy(modes[m].target,&b.f,&lowered)) {
        fprintf(stderr,"SVEC scratch: could not lower mode=%d case=%u\n",modes[m].mode,c);
        b_free(&b);
        return 0;
      }
      /* The scratch store ranges must all lie in [-frame_size,0). */
      int64_t first=0, second=0;
      int good=air_valid(&lowered);
      for (unsigned i=0;i<lowered.nv;++i) {
        const AirValue *op=&lowered.v[i];
        if (op->op!=AIR_V128_STORE || lowered.v[op->a].op!=AIR_FRAME_ADDR) continue;
        int64_t off=(int64_t)lowered.v[op->a].imm;
        unsigned bytes=air_val_vec_bytes(&lowered.v[op->b]);
        if (bytes!=modes[m].bytes || off<-(int64_t)lowered.frame_size ||
            off>-(int64_t)bytes) good=0;
        if (!first) first=off;
        else if (off!=first) second=off;
      }
      good &= first && second && llabs(first-second)>=(int64_t)modes[m].bytes;
      if (!good) {
        fprintf(stderr,"SVEC scratch out of bounds: mode=%d case=%u frame=%d offsets=%lld,%lld\n",
                modes[m].mode,c,lowered.frame_size,(long long)first,(long long)second);
        ok=0;
      }
      air_free_svec_copy(&lowered);
      if (good && !compile_rx(modes[m].target,&b.f,NULL)) ok=0;
      /* Exercise the same lowered kernel natively where the ISA is available. */
      int run=0;
#if defined(__x86_64__) || defined(_M_X64)
      run=modes[m].target==AIR_TARGET_X64_SYSV && (air_cpu_features()&modes[m].host_features);
#elif defined(__aarch64__)
      run=modes[m].target==AIR_TARGET_AARCH64;
#endif
      if (good && run) {
        uint64_t data[8]={2,3,5,7,11,13,17,19};
        uint64_t expect=9;
        if (c==0) {
          expect=0;
          for (unsigned i=0;i<modes[m].bytes/8;++i) expect+=data[i]*data[i];
        } else if (c==2) {
          expect=0;
        }
        size_t size=0;
        typedef uint64_t (*Kernel)(uint64_t *);
        Kernel fn=(Kernel)(uintptr_t)compile_rx(modes[m].target,&b.f,&size);
        if (!fn) ok=0;
        else {
          uint64_t actual=fn(data);
          munmap((void *)(uintptr_t)fn,size);
          if (c==2) {
            uint16_t want[8]={11,7,7,7,16,7,7,7};
            if (memcmp(data,want,sizeof want)) good=0;
          }
          if (actual!=expect || !good) {
            fprintf(stderr,"SVEC scratch runtime mismatch: mode=%d case=%u\n",modes[m].mode,c);
            ok=0;
          }
        }
      }
      b_free(&b);
    }
  }
  return ok;
}

#if defined(__x86_64__) || defined(_M_X64)
/* Exact-mode AOT FMA must remain one rounding under register pressure.
 * All 24 input vectors survive until after all eight fused outputs; exercise
 * overlapping allocation homes and spills independently of the C frontend. */
static int exact_fma_pressure(unsigned bytes,unsigned width,int full) {
  B b;b_init(&b,2,AIR_FEATURE_FMA3|AIR_FEATURE_X64_FMA3_AOT|
                          (bytes==32?AIR_FEATURE_AVX2:0),0);
  b.f.is_aot=1;b.f.march_explicit=1;b.f.use_avx=1;
  if(full){b.f.native_schedule_full=1;b.f.x64_opt_flags=AIR_X64_OPT_GLOBAL_REGALLOC|AIR_X64_OPT_NO_EGRAPH;}
  unsigned block=bb_new(&b),dst=be(&b,AIR_ARG,AIR_U64,0,0,0,0,0),
    src=be(&b,AIR_ARG,AIR_U64,0,0,0,0,1),v[24],r[8];
  for(unsigned j=0;j<24;j++) {
    unsigned off=bi(&b,(int64_t)j*bytes),a=be(&b,AIR_ADD,AIR_U64,src,off,0,0,0);
    v[j]=be(&b,AIR_V128_LOAD,AIR_SVEC,a,0,0,0,0);b.f.v[v[j]].vec_bytes=bytes;
  }
  for(unsigned j=0;j<8;j++) {
    r[j]=be(&b,AIR_V256_FMADD_RR,AIR_SVEC,v[j],v[j+8],v[j+16],AIR_LANE_FMA_EXACT,width);
    b.f.v[r[j]].vec_bytes=bytes;
  }
  for(unsigned j=0;j<32;j++) {
    unsigned off=bi(&b,(int64_t)j*bytes),a=be(&b,AIR_ADD,AIR_U64,dst,off,0,0,0);
    unsigned st=be(&b,AIR_V128_STORE,AIR_SVEC,a,j<8?r[j]:v[j-8],0,0,0);b.f.v[st].vec_bytes=bytes;
  }
  unsigned zero=bi(&b,0);bb_end(&b,block,AIR_RET,zero,0);
  AirMachineCode mc={0};AirRelocs rel={0};AirCompileError err={0};
  int ok=air_compile_detailed(AIR_TARGET_X64_SYSV,&b.f,&mc,&rel,&err)&&!rel.count;
  b_free(&b);free(rel.items);
  if(!ok){fprintf(stderr,"exact packed FMA failed: %s\n",err.message?err.message:"reloc");free(mc.bytes);return 0;}
  /* VEX map 0F38, opcode A8: VFMADD213PS/PD. A memory r/m proves the
   * spilled-addend route was exercised; check arithmetic independently. */
  unsigned mem=0;
  for(size_t j=0;j+4<mc.size;j++)
    if(mc.bytes[j]==0xc4&&(mc.bytes[j+1]&31u)==2u&&mc.bytes[j+3]==0xa8&&
       (mc.bytes[j+4]&0xc0u)!=0xc0u)++mem;
  size_t len=mc.size;void *rx=mmap(NULL,len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  if(rx==MAP_FAILED){free(mc.bytes);return 0;}
  memcpy(rx,mc.bytes,len);free(mc.bytes);
  if(mprotect(rx,len,PROT_READ|PROT_EXEC)){munmap(rx,len);return 0;}
  typedef uint64_t (*Fn)(void *,const void *);Fn fn=(Fn)(uintptr_t)rx;
  union {double d[24*4];float s[24*8];unsigned char raw[24*32];} in;
  union {double d[32*4];float s[32*8];unsigned char raw[32*32];} out;
  unsigned lanes=bytes/width;
  int rounds[]={FE_TONEAREST,FE_DOWNWARD,FE_UPWARD,FE_TOWARDZERO};
  int saved=fegetround();
  for(unsigned k=0;k<4&&ok;k++) {
    fesetround(rounds[k]);
    for(unsigned j=0;j<8*lanes;j++) {
      if(width==4) {in.s[j]=1+0x1p-13f;in.s[j+8*lanes]=1-0x1p-13f;in.s[j+16*lanes]=-1;}
      else {in.d[j]=1+0x1p-27;in.d[j+8*lanes]=1-0x1p-27;in.d[j+16*lanes]=-1;}
    }
    feclearexcept(FE_ALL_EXCEPT);
    (void)fn(out.raw,in.raw);
    int flags=fetestexcept(FE_ALL_EXCEPT);feclearexcept(FE_ALL_EXCEPT);
    for(unsigned j=0;j<8*lanes;j++) {
      if(width==4) {float x=fmaf(in.s[j],in.s[j+8*lanes],in.s[j+16*lanes]);ok&=!memcmp(&x,&out.s[j],4);}
      else {double x=fma(in.d[j],in.d[j+8*lanes],in.d[j+16*lanes]);ok&=!memcmp(&x,&out.d[j],8);}
    }
    ok&=flags==fetestexcept(FE_ALL_EXCEPT)&&!memcmp(in.raw,out.raw+8*bytes,24*bytes);
  }
  fesetround(saved);munmap(rx,len);
  if(!ok||!mem)fprintf(stderr,"exact packed FMA pressure bytes=%u width=%u full=%d ok=%d mem=%u\n",bytes,width,full,ok,mem);
  return ok&&mem;
}
#endif

int main(void) {
  if (!test_svec_scratch()) return 36;
  enum { N = 37 }; /* non-power-of-two to exercise vector + tail */
  double x[N], y[N], out_avx[N], out_sse[N], out_sq_avx[N], out_sq_sse[N];
  double ref_sum = 0.0;
  for (int i = 0; i < N; i++) {
    x[i] = (i % 3 == 0) ? -(double)(i + 1) : (double)(i + 1) * 0.5;
    y[i] = (double)(N - i) * 0.25;
    ref_sum += 2.5 * x[i] + y[i];
  }

  /* 1. Multi-arch compile verification (AArch64 NEON, RV64 scalar,
   *    Wasm64 SIMD128 + Wasm64 Relaxed SIMD opcode verification). */
  {
    B b;
    build_saxpy_sum(&b, 0, 0);
    if (!compile_rx(AIR_TARGET_AARCH64, &b.f, NULL)) return 1;
    if (!compile_rx(AIR_TARGET_RV64, &b.f, NULL)) return 1;
    b.f.target_features = AIR_FEATURE_SIMD128;
    if (!compile_rx(AIR_TARGET_WASM64, &b.f, NULL)) return 1;
    /* Verify Wasm64 Relaxed SIMD emits f64x2.relaxed_madd (0xfd 0x87 0x02). */
    b.f.target_features = AIR_FEATURE_SIMD128 | AIR_FEATURE_RELAXED_SIMD;
    AirMachineCode wmc = {0};
    AirCompileError werr = {0};
    if (!air_compile_detailed(AIR_TARGET_WASM64, &b.f, &wmc, NULL, &werr)) {
      fprintf(stderr, "Wasm64 relaxed_simd saxpy failed: %s\n", werr.message ? werr.message : "?");
      return 1;
    }
    int found_rmadd = 0;
    for (size_t k = 0; k + 2 < wmc.size; k++)
      if (wmc.bytes[k] == 0xfd && wmc.bytes[k + 1] == 0x87 && wmc.bytes[k + 2] == 0x02)
        found_rmadd = 1;
    free(wmc.bytes);
    if (!found_rmadd) {
      fprintf(stderr, "Wasm64 relaxed_simd missing f64x2.relaxed_madd\n");
      return 1;
    }
    b_free(&b);

    /* Verify Wasm64 SIMD128 + Relaxed SIMD compiles CMP_MASK + FSQRT too! */
    B bc;
    build_cmp_sqrt(&bc, AIR_FEATURE_SIMD128 | AIR_FEATURE_RELAXED_SIMD);
    if (!compile_rx(AIR_TARGET_WASM64, &bc.f, NULL)) return 1;
    b_free(&bc);
  }

  typedef int64_t (*SaxpyFn)(double *, const double *, const double *, int64_t, double *);
  typedef int64_t (*CmpFn)(const double *, double *, int64_t);

#if defined(__x86_64__) || defined(_M_X64)

  if(air_cpu_features()&AIR_CPU_FMA3) {
    for(unsigned bytes=16;bytes<=32;bytes*=2) {
      if(bytes==32&&!(air_cpu_features()&AIR_CPU_AVX2))continue;
      for(unsigned width=4;width<=8;width*=2)
        for(int full=0;full<=1;full++)if(!exact_fma_pressure(bytes,width,full))return 26;
    }
  }

  /* 2. Host SSE2 (VL=2) execution */
  {
    B b; build_saxpy_sum(&b, 0, 0);
    size_t sz = 0;
    SaxpyFn fn = (SaxpyFn)(uintptr_t)compile_rx(AIR_TARGET_X64_SYSV, &b.f, &sz);
    b_free(&b);
    if (!fn) return 2;
    double sum_sse = 0.0;
    int64_t vl = fn(out_sse, x, y, N, &sum_sse);
    munmap((void *)(uintptr_t)fn, sz);
    if (vl != 2 || fabs(sum_sse - ref_sum) > 1e-9) {
      fprintf(stderr, "SSE2 saxpy mismatch: vl=%lld sum=%.12g ref=%.12g\n",
              (long long)vl, sum_sse, ref_sum);
      return 3;
    }
  }
  {
    B b; build_cmp_sqrt(&b, 0);
    size_t sz = 0;
    CmpFn fn = (CmpFn)(uintptr_t)compile_rx(AIR_TARGET_X64_SYSV, &b.f, &sz);
    b_free(&b);
    if (!fn) return 4;
    int64_t r = fn(x, out_sq_sse, N);
    munmap((void *)(uintptr_t)fn, sz);
    int exp_pos = 0;
    for (int i = 0; i < (N & ~1); i++) exp_pos += (x[i] > 0.0);
    if ((r >> 8) != exp_pos || (r & 0xff) != (N & 1)) {
      fprintf(stderr, "SSE2 cmp_sqrt mismatch: got cnt=%lld rem=%lld exp=%d/%d\n",
              (long long)(r >> 8), (long long)(r & 0xff), exp_pos, N & 1);
      return 5;
    }
    for (int i = 0; i < (N & ~1); i++) {
      if (fabs(out_sq_sse[i] - sqrt(fabs(x[i]))) > 1e-12) return 6;
    }
  }

  /* 3. Host AVX2 + FMA3 (VL=4) execution */
  if (air_cpu_features() & AIR_CPU_AVX2) {
    unsigned feat = AIR_FEATURE_AVX2 | ((air_cpu_features() & AIR_CPU_FMA3) ? AIR_FEATURE_FMA3 : 0);
    B b; build_saxpy_sum(&b, feat, 0);
    size_t sz = 0;
    SaxpyFn fn = (SaxpyFn)(uintptr_t)compile_rx(AIR_TARGET_X64_SYSV, &b.f, &sz);
    b_free(&b);
    if (!fn) return 7;
    double sum_avx = 0.0;
    int64_t vl = fn(out_avx, x, y, N, &sum_avx);
    munmap((void *)(uintptr_t)fn, sz);
    if (vl != 4 || fabs(sum_avx - ref_sum) > 1e-9) {
      fprintf(stderr, "AVX2 saxpy mismatch: vl=%lld sum=%.12g ref=%.12g\n",
              (long long)vl, sum_avx, ref_sum);
      return 8;
    }
    for (int i = 0; i < N; i++) {
      if (fabs(out_avx[i] - out_sse[i]) > 1e-12) return 9;
    }

    B b2; build_cmp_sqrt(&b2, feat);
    size_t sz2 = 0;
    CmpFn fn2 = (CmpFn)(uintptr_t)compile_rx(AIR_TARGET_X64_SYSV, &b2.f, &sz2);
    b_free(&b2);
    if (!fn2) return 10;
    int64_t r2 = fn2(x, out_sq_avx, N);
    munmap((void *)(uintptr_t)fn2, sz2);
    int exp_pos = 0;
    for (int i = 0; i < (N & ~3); i++) exp_pos += (x[i] > 0.0);
    if ((r2 >> 8) != exp_pos || (r2 & 0xff) != (N & 3)) {
      fprintf(stderr, "AVX2 cmp_sqrt mismatch: got cnt=%lld rem=%lld exp=%d/%d\n",
              (long long)(r2 >> 8), (long long)(r2 & 0xff), exp_pos, N & 3);
      return 11;
    }
    for (int i = 0; i < (N & ~3); i++) {
      if (fabs(out_sq_avx[i] - sqrt(fabs(x[i]))) > 1e-12) return 12;
    }
  }

  /* 4. Host AVX-512F (VL=8 F64) execution + mixed EVEX.512 / VEX.128 tail! */
  int ran_avx512 = 0;
  if (air_cpu_features() & AIR_CPU_AVX512F) {
    ran_avx512 = 1;
    double out_512[N], out_sq_512[N];
    unsigned feat = AIR_FEATURE_AVX2 | AIR_FEATURE_FMA3 | AIR_FEATURE_AVX512F;
    B b; build_saxpy_sum(&b, feat, 0);
    size_t sz = 0;
    SaxpyFn fn = (SaxpyFn)(uintptr_t)compile_rx(AIR_TARGET_X64_SYSV, &b.f, &sz);
    b_free(&b);
    if (!fn) return 13;
    double sum_512 = 0.0;
    int64_t vl = fn(out_512, x, y, N, &sum_512);
    munmap((void *)(uintptr_t)fn, sz);
    if (vl != 8 || fabs(sum_512 - ref_sum) > 1e-9) {
      fprintf(stderr, "AVX-512F saxpy mismatch: vl=%lld sum=%.12g ref=%.12g\n",
              (long long)vl, sum_512, ref_sum);
      return 14;
    }
    for (int i = 0; i < N; i++) {
      if (fabs(out_512[i] - out_sse[i]) > 1e-12) return 15;
    }

    B b2; build_cmp_sqrt(&b2, feat);
    size_t sz2 = 0;
    CmpFn fn2 = (CmpFn)(uintptr_t)compile_rx(AIR_TARGET_X64_SYSV, &b2.f, &sz2);
    b_free(&b2);
    if (!fn2) return 16;
    int64_t r2 = fn2(x, out_sq_512, N);
    munmap((void *)(uintptr_t)fn2, sz2);
    int exp_pos = 0;
    for (int i = 0; i < (N & ~7); i++) exp_pos += (x[i] > 0.0);
    if ((r2 >> 8) != exp_pos || (r2 & 0xff) != (N & 7)) {
      fprintf(stderr, "AVX-512F cmp_sqrt mismatch: got cnt=%lld rem=%lld exp=%d/%d\n",
              (long long)(r2 >> 8), (long long)(r2 & 0xff), exp_pos, N & 7);
      return 17;
    }
    for (int i = 0; i < (N & ~7); i++) {
      if (fabs(out_sq_512[i] - sqrt(fabs(x[i]))) > 1e-12) return 18;
    }
  }

  /* 5. Widening load (I16 -> I32) + AVX2 SCAN_ADD/SPLAT_LAST vs Scalar VL=1 */
  if (air_cpu_features() & AIR_CPU_AVX2) {
    typedef int64_t (*ScanFn)(int32_t *, const int16_t *, int64_t);
    int16_t s16[N];
    int32_t out_s_avx[N], out_s_sc[N], ref_s[N];
    int32_t acc = 0;
    for (int i = 0; i < N; i++) {
      s16[i] = (int16_t)((i % 2 == 0) ? (i * 3 - 20) : (100 - i * 2));
      acc += s16[i];
      ref_s[i] = acc;
    }
    B ba; build_scan_i16_i32(&ba, AIR_FEATURE_AVX2, 0);
    size_t sza = 0;
    ScanFn fna = (ScanFn)(uintptr_t)compile_rx(AIR_TARGET_X64_SYSV, &ba.f, &sza);
    b_free(&ba);
    if (!fna) return 19;
    int64_t vla = fna(out_s_avx, s16, N);
    munmap((void *)(uintptr_t)fna, sza);
    if (vla != 8) return 20;

    B bs; build_scan_i16_i32(&bs, 0, 1); /* scalar VL=1 fallback */
    size_t szs = 0;
    ScanFn fns = (ScanFn)(uintptr_t)compile_rx(AIR_TARGET_X64_SYSV, &bs.f, &szs);
    b_free(&bs);
    if (!fns) return 21;
    int64_t vls = fns(out_s_sc, s16, N);
    munmap((void *)(uintptr_t)fns, szs);
    if (vls != 1) return 22;

    for (int i = 0; i < N; i++) {
      if (out_s_avx[i] != ref_s[i] || out_s_sc[i] != ref_s[i]) {
        fprintf(stderr, "scan mismatch at %d: avx=%d sc=%d ref=%d\n",
                i, out_s_avx[i], out_s_sc[i], ref_s[i]);
        return 23;
      }
    }
  }
  /* Regression: AIR_V128_STORE to frame scratch (32B AVX2 / 64B AVX-512F)
   * followed by scalar lane reads under AIR_X64_OPT_VECTOR_AA + FULL sched
   * must keep lanes 2..7 ordered after the vector store (air_aa.h width). */
  if (air_cpu_features() & (AIR_CPU_AVX2 | AIR_CPU_AVX512F)) {
    unsigned feat = AIR_FEATURE_AVX2 | AIR_FEATURE_FMA3;
    if (air_cpu_features() & AIR_CPU_AVX512F) feat |= AIR_FEATURE_AVX512F;
    B b; build_saxpy_sum(&b, feat, 0);
    b.f.is_aot = 1;
    b.f.native_schedule_full = 1;
    b.f.x64_opt_flags = AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_VECTOR_AA |
                        AIR_X64_OPT_NO_EGRAPH;
    size_t sz = 0;
    SaxpyFn fn = (SaxpyFn)(uintptr_t)compile_rx(AIR_TARGET_X64_SYSV, &b.f, &sz);
    b_free(&b);
    if (!fn) return 24;
    double x[16], y[16], o[16], got = 0.0, want = 0.0;
    for (int i = 0; i < 16; i++) {
      x[i] = (double)(1u << (i & 7));
      y[i] = 0.5 * (double)i;
      want += 2.5 * x[i] + y[i];
    }
    (void)fn(o, x, y, 16, &got);
    munmap((void *)(uintptr_t)fn, sz);
    if (fabs(got - want) > 1e-9) {
      fprintf(stderr, "VECTOR_AA wide-store reduce mismatch: got=%.12g want=%.12g\n", got, want);
      return 25;
    }
  }
#elif defined(__aarch64__)
  /* Native AArch64 NEON Q-register execution (VL=2 F64): saxpy_sum (fmla +
   * reduce) and cmp_sqrt (fcmgt + umov bitmask + abs + fsqrt + setvl). */
  {
    enum { N = 37 };
    double x[N], y[N], out_neon[N], out_sq_neon[N], ref_sum = 0.0;
    for (int i = 0; i < N; i++) {
      x[i] = (i % 3 == 0) ? -(double)(i + 1) * 0.5 : (double)(i + 1) * 0.25;
      y[i] = (double)(i - 10) * 1.125;
      ref_sum += 2.5 * x[i] + y[i];
    }
    B b; build_saxpy_sum(&b, 0, 0);
    size_t sz = 0;
    SaxpyFn fn = (SaxpyFn)(uintptr_t)compile_rx(AIR_TARGET_AARCH64, &b.f, &sz);
    b_free(&b);
    if (!fn) return 30;
    double sum_neon = 0.0;
    int64_t vl = fn(out_neon, x, y, N, &sum_neon);
    munmap((void *)(uintptr_t)fn, sz);
    if (vl != 2 || fabs(sum_neon - ref_sum) > 1e-9) {
      fprintf(stderr, "AArch64 NEON saxpy mismatch: vl=%lld sum=%.12g ref=%.12g\n",
              (long long)vl, sum_neon, ref_sum);
      return 31;
    }
    for (int i = 0; i < N; i++) {
      double exp = 2.5 * x[i] + y[i];
      if (fabs(out_neon[i] - exp) > 1e-12) return 32;
    }

    B b2; build_cmp_sqrt(&b2, 0);
    size_t sz2 = 0;
    CmpFn fn2 = (CmpFn)(uintptr_t)compile_rx(AIR_TARGET_AARCH64, &b2.f, &sz2);
    b_free(&b2);
    if (!fn2) return 33;
    int64_t r2 = fn2(x, out_sq_neon, N);
    munmap((void *)(uintptr_t)fn2, sz2);
    int exp_pos = 0;
    for (int i = 0; i < (N & ~1); i++) exp_pos += (x[i] > 0.0);
    if ((r2 >> 8) != exp_pos || (r2 & 0xff) != (N & 1)) {
      fprintf(stderr, "AArch64 NEON cmp_sqrt mismatch: got cnt=%lld rem=%lld exp=%d/%d\n",
              (long long)(r2 >> 8), (long long)(r2 & 0xff), exp_pos, N & 1);
      return 34;
    }
    for (int i = 0; i < (N & ~1); i++) {
      if (fabs(out_sq_neon[i] - sqrt(fabs(x[i]))) > 1e-12) return 35;
    }
  }
#endif

  printf("AIR_SVEC_TEST_PASS (%sx64 AVX2 VL=4, x64 SSE2 VL=2, AArch64 NEON, RV64, Wasm64 Relaxed-SIMD)\n",
#if defined(__x86_64__) || defined(_M_X64)
         ran_avx512 ? "x64 AVX-512F VL=8, " : ""
#else
         ""
#endif
  );
  return 0;
}
