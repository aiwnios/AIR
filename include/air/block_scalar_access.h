/* Scalar integer operations shared by dominated facts and loop forwarding.
 * Keep the allowlist closed to new memory modes and effectful operations. */
#pragma once
#include "block_aa.h"

static inline int air_scalar_pure(AirOp op) {
  switch(op){
  case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_COPY:
  case AIR_VGET: case AIR_VSET: case AIR_FRAME_ADDR: case AIR_DATA_ADDR:
  case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR:
  case AIR_SAR: case AIR_ICMP: case AIR_SELECT:return 1;
  default:return 0;
  }
}
static inline int air_scalar_load(const AirValue *v) {
  unsigned w=(unsigned)v->aux&15;
  return v->op==AIR_LOAD && !v->symbol_kind && (v->type==AIR_U64||v->type==AIR_I64) &&
      (w==1||w==2||w==4||w==8) && !((unsigned)v->aux&~31u);
}
static inline int air_scalar_store(const AirFunction *f,const AirValue *v,unsigned w) {
  return v->op==AIR_STORE && (unsigned)v->aux==w && !v->symbol_kind &&
         air_int_width(f->v[v->b].type)==64;
}
