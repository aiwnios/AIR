/* AIRPL Direct AIR-IR Builder DSL (Arthur-Whitney-inspired, self-documenting).
 *
 * Emitting AirFunction SSA blocks and V128 loops directly via raw ab_emit()
 * calls buries loop structure under `0, 0, 0` argument padding. This header
 * binds a compact, rhythmic vocabulary to the in-scope `AirBuilder *ab` so
 * fused map/reduce/scan/compress/matmul/rank kernels read like structured
 * pseudocode with zero runtime overhead. */
#ifndef AIR_APL_AIR_DSL_H
#define AIR_APL_AIR_DSL_H

#include "air/air.h"
#include "apl.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  AirFunction f;
  uint8_t param_f64[6];
  uint8_t param_restrict[6];
} AirBuilder;

static inline void ab_init(AirBuilder *ab, unsigned argc) {
  memset(ab, 0, sizeof *ab);
  ab->f.vcap = 256;
  ab->f.v = (AirValue *)calloc(ab->f.vcap, sizeof(AirValue));
  ab->f.bcap = 16;
  ab->f.block = (AirBlock *)calloc(ab->f.bcap, sizeof(AirBlock));
  ab->f.varcap = 48;
  ab->f.vars = (AirVar *)calloc(ab->f.varcap, sizeof(AirVar));
  ab->f.argc = argc;
  ab->f.param_cap = argc;
  ab->f.param_f64 = ab->param_f64;
  ab->f.param_restrict = ab->param_restrict;
  ab->param_restrict[0] = 1; /* dst is always a freshly allocated disjoint buffer */
  ab->f.cir_frame_private = 1;
  ab->f.use_cfg_analysis = 1;
  ab->f.enable_unroll = 1;
  ab->f.x64_opt_flags = AIR_X64_OPT_REMAT | AIR_X64_OPT_VAR_HOME_REUSE |
                        AIR_X64_OPT_CMOV_COST | AIR_X64_OPT_STRICT_ALIAS |
                        AIR_X64_OPT_VECTOR_AA;
}

static inline void ab_dispose(AirBuilder *ab) {
  free(ab->f.v);
  free(ab->f.block);
  free(ab->f.vars);
  memset(ab, 0, sizeof *ab);
}

static inline unsigned ab_var(AirBuilder *ab, AirType ty) {
  if (ab->f.nvars == ab->f.varcap) {
    ab->f.varcap *= 2;
    ab->f.vars = (AirVar *)realloc(ab->f.vars, ab->f.varcap * sizeof(AirVar));
  }
  unsigned id = ab->f.nvars++;
  ab->f.vars[id] = (AirVar){.type = ty, .uses = 1};
  return id;
}

static inline unsigned ab_emit(AirBuilder *ab, AirOp op, AirType ty,
                               unsigned a, unsigned b, unsigned c,
                               int aux, uint64_t imm) {
  if (ab->f.nv == ab->f.vcap) {
    ab->f.vcap *= 2;
    ab->f.v = (AirValue *)realloc(ab->f.v, ab->f.vcap * sizeof(AirValue));
  }
  unsigned id = ab->f.nv++;
  ab->f.v[id] = (AirValue){
      .op = op, .type = ty, .a = a, .b = b, .c = c, .aux = aux, .imm = imm};
  return id;
}

static inline unsigned ab_imm_i64(AirBuilder *ab, int64_t v) {
  return ab_emit(ab, AIR_IMM, AIR_I64, 0, 0, 0, 0, (uint64_t)v);
}

static inline unsigned ab_imm_f64(AirBuilder *ab, double v) {
  uint64_t bits;
  memcpy(&bits, &v, 8);
  return ab_emit(ab, AIR_IMM, AIR_F64, 0, 0, 0, 0, bits);
}

static inline unsigned ab_vget(AirBuilder *ab, unsigned var_id) {
  ab->f.vars[var_id].uses++;
  return ab_emit(ab, AIR_VGET, ab->f.vars[var_id].type, 0, 0, 0, 0, var_id);
}

static inline unsigned ab_vset(AirBuilder *ab, unsigned var_id, unsigned val) {
  return ab_emit(ab, AIR_VSET, ab->f.vars[var_id].type, val, 0, 0, 0, var_id);
}

static inline unsigned ab_begin_block(AirBuilder *ab) {
  if (ab->f.nb == ab->f.bcap) {
    ab->f.bcap *= 2;
    ab->f.block = (AirBlock *)realloc(ab->f.block, ab->f.bcap * sizeof(AirBlock));
  }
  unsigned bid = ab->f.nb++;
  ab->f.block[bid] = (AirBlock){.start = ab->f.nv, .end = ab->f.nv, .exit = AIR_NEXT};
  return bid;
}

static inline void ab_seal(AirBuilder *ab, unsigned bid, AirExit exit,
                           unsigned res, unsigned target) {
  ab->f.block[bid].end = ab->f.nv;
  ab->f.block[bid].exit = exit;
  ab->f.block[bid].result = res;
  ab->f.block[bid].target = target;
}

static inline unsigned ab_load_elem(AirBuilder *ab, uint8_t elem, unsigned addr) {
  if (elem == APL_F64) return ab_emit(ab, AIR_LOAD, AIR_F64, addr, 0, 0, 8 | 32, 0);
  if (elem == APL_I64) return ab_emit(ab, AIR_LOAD, AIR_I64, addr, 0, 0, 8, 0);
  return ab_emit(ab, AIR_LOAD, AIR_I64, addr, 0, 0, 1, 0);
}

static inline void ab_store_elem(AirBuilder *ab, uint8_t elem, unsigned addr, unsigned val) {
  AirType ty = (elem == APL_F64) ? AIR_F64 : AIR_I64;
  int aux = (elem == APL_F64) ? (8 | 32) : (elem == APL_I64 ? 8 : 1);
  (void)ab_emit(ab, AIR_STORE, ty, addr, val, 0, aux, 0);
}

/* ---- Whitney-style AIR IR Emitter Vocabulary (bound to `AirBuilder *ab`) ---- */

#define AB_BEGIN(argc) AirBuilder _ab_s, *ab = &_ab_s; ab_init(ab, (argc))
#define AB_END()       ab_dispose(ab)

/* Constants, parameters, frame cells, and AirVars */
#define ARG(k)     ab_emit(ab, AIR_ARG, AIR_I64, 0, 0, 0, 0, (uint64_t)(k))
#define I(v)       ab_imm_i64(ab, (int64_t)(v))
#define U(v)       ab_emit(ab, AIR_IMM, AIR_I64, 0, 0, 0, 0, (uint64_t)(v))
#define F(v)       ab_imm_f64(ab, (double)(v))
#define FRAME(off) ab_emit(ab, AIR_FRAME_ADDR, AIR_I64, 0, 0, 0, 0, (uint64_t)(int64_t)(off))
#define VAR(ty)    ab_var(ab, (ty))
#define VI64()     ab_var(ab, AIR_I64)
#define VF64()     ab_var(ab, AIR_F64)
#define VV128()    ab_var(ab, AIR_V128)
#define VG(v)      ab_vget(ab, (v))
#define VS(v, x)   ab_vset(ab, (v), (x))

/* 64-bit integer & bitwise arithmetic */
#define ADD(a, b)  ab_emit(ab, AIR_ADD, AIR_I64, (a), (b), 0, 0, 0)
#define SUB(a, b)  ab_emit(ab, AIR_SUB, AIR_I64, (a), (b), 0, 0, 0)
#define MUL(a, b)  ab_emit(ab, AIR_MUL, AIR_I64, (a), (b), 0, 0, 0)
#define BAND(a, b) ab_emit(ab, AIR_AND, AIR_I64, (a), (b), 0, 0, 0)
#define BOR(a, b)  ab_emit(ab, AIR_OR,  AIR_I64, (a), (b), 0, 0, 0)
#define BXOR(a, b) ab_emit(ab, AIR_XOR, AIR_I64, (a), (b), 0, 0, 0)
#define SHL(a, b)  ab_emit(ab, AIR_SHL, AIR_I64, (a), (b), 0, 0, 0)
#define INEG(a)    ab_emit(ab, AIR_NEG, AIR_I64, (a), 0,   0, 0, 0)

/* Integer comparisons & selects */
#define IC(cc, a, b) ab_emit(ab, AIR_ICMP, AIR_I64, (a), (b), 0, (cc), 0)
#define ULT(a, b)    IC(AIR_CC_ULT, (a), (b))
#define SLT(a, b)    IC(AIR_CC_SLT, (a), (b))
#define SGT(a, b)    IC(AIR_CC_SGT, (a), (b))
#define IEQ(a, b)    IC(AIR_CC_EQ,  (a), (b))
#define INE(a, b)    IC(AIR_CC_NE,  (a), (b))
#define SELI(c,a,b)  ab_emit(ab, AIR_SELECT, AIR_I64, (c), (a), (b), 0, 0)
#define SELF(c,a,b)  ab_emit(ab, AIR_SELECT, AIR_F64, (c), (a), (b), 0, 0)

/* Double-precision floating-point ops */
#define FADD(a, b)   ab_emit(ab, AIR_FADD, AIR_F64, (a), (b), 0, 0, 0)
#define FSUB(a, b)   ab_emit(ab, AIR_FSUB, AIR_F64, (a), (b), 0, 0, 0)
#define FMUL(a, b)   ab_emit(ab, AIR_FMUL, AIR_F64, (a), (b), 0, 0, 0)
#define FDIV(a, b)   ab_emit(ab, AIR_FDIV, AIR_F64, (a), (b), 0, 0, 0)
#define FNEG(a)      ab_emit(ab, AIR_FNEG, AIR_F64, (a), 0,   0, 0, 0)
#define FABS(a)      ab_emit(ab, AIR_FABS, AIR_F64, (a), 0,   0, 0, 0)
#define I2F(a)       ab_emit(ab, AIR_I2F,  AIR_F64, (a), 0,   0, 0, 0)
#define FC(cc, a, b) ab_emit(ab, AIR_FCMP, AIR_I64, (a), (b), 0, (cc), 0)
#define FLT(a, b)    FC(AIR_CC_SLT, (a), (b))
#define FLE(a, b)    FC(AIR_CC_SLE, (a), (b))
#define FEQ(a, b)    FC(AIR_CC_EQ,  (a), (b))
#define FGT(a, b)    FC(AIR_CC_SGT, (a), (b))
#define FGE(a, b)    FC(AIR_CC_SGE, (a), (b))
#define FNE(a, b)    FC(AIR_CC_NE,  (a), (b))

/* Typed scalar & byte-indexed loads/stores */
#define LD8(p)         ab_emit(ab, AIR_LOAD, AIR_I64, (p), 0, 0, 1,      0)
#define LD64(p)        ab_emit(ab, AIR_LOAD, AIR_I64, (p), 0, 0, 8,      0)
#define LDF(p)         ab_emit(ab, AIR_LOAD, AIR_F64, (p), 0, 0, 8 | 32, 0)
#define LD_E(e, p)     ab_load_elem(ab, (e), (p))
#define ST8(p, v)      ab_emit(ab, AIR_STORE, AIR_I64, (p), (v), 0, 1,      0)
#define ST64(p, v)     ab_emit(ab, AIR_STORE, AIR_I64, (p), (v), 0, 8,      0)
#define STF(p, v)      ab_emit(ab, AIR_STORE, AIR_F64, (p), (v), 0, 8 | 32, 0)
#define ST_E(e, p, v)  ab_store_elem(ab, (e), (p), (v))
#define IDX8(base, i)    ADD((base), SHL((i), I(3)))
#define LD_TAB(base, k)  LD64((k) ? ADD((base), I((int64_t)(k) * 8)) : (base))
#define SCALE(idx, esz)  ((esz) == 1 ? (idx) : ((esz) == 8 ? SHL((idx), I(3)) : MUL((idx), I(esz))))
#define TO_F64(v, elem)  ((elem) == APL_F64 ? (v) : I2F((v)))

/* 128-bit Register-SSA SIMD (AIR_V128) */
#define VLD(p)            ab_emit(ab, AIR_V128_LOAD,     AIR_V128, (p), 0,   0, 0,    0)
#define VST(p, v)         ab_emit(ab, AIR_V128_STORE,    AIR_I64,  (p), (v), 0, 0,    0)
#define VSPLAT(w, s)      ab_emit(ab, AIR_V128_SPLAT_RR, AIR_V128, (s), 0,   0, 0,    (w))
#define VLANE(op, w, a,b) ab_emit(ab, AIR_V128_LANE_RR,  AIR_V128, (a), (b), 0, (op), (w))

/* Basic-block framing & forward target patching */
#define BLK(name)          unsigned b_##name = ab_begin_block(ab)
#define END_NEXT(name)     ab_seal(ab, b_##name, AIR_NEXT, 0,     0)
#define END_JMP(name, tgt) ab_seal(ab, b_##name, AIR_JMP,  0,     b_##tgt)
#define END_JNZ(name, c)   ab_seal(ab, b_##name, AIR_JNZ,  (c),   0)
#define END_JNZ_T(n, c, t) ab_seal(ab, b_##n,    AIR_JNZ,  (c),   b_##t)
#define END_RET(name, v)   ab_seal(ab, b_##name, AIR_RET,  (v),   0)
#define PATCH(from, to)    (ab->f.block[b_##from].target = b_##to)

#endif /* AIR_APL_AIR_DSL_H */
