/* Bounded Apter-style frontend batch: densely indexed, separately stored
 * columns with a monotonic active-order walk. This is not a wire format,
 * general CFG arena, or the AIR scheduler's independent Apter-64 masks. */
#pragma once
#include "air/cir_scalar.h"

#ifndef AIR_EXPERIMENTAL_SHARED_CIR_COLUMNS
#define AIR_EXPERIMENTAL_SHARED_CIR_COLUMNS 0
#endif
#if AIR_EXPERIMENTAL_SHARED_CIR_COLUMNS && !AIR_EXPERIMENTAL_SHARED_CIR_SCALAR
#error "AIR_EXPERIMENTAL_SHARED_CIR_COLUMNS requires shared scalar lowering"
#endif

enum { AIR_CIR_SCALAR_COLUMN_CAP = 32 };

typedef struct {
  uint32_t orders[AIR_CIR_SCALAR_COLUMN_CAP];
  uint8_t ops[AIR_CIR_SCALAR_COLUMN_CAP], result_types[AIR_CIR_SCALAR_COLUMN_CAP];
  /* Operands are bound only at their original lowering site. */
  unsigned lhs[AIR_CIR_SCALAR_COLUMN_CAP], rhs[AIR_CIR_SCALAR_COLUMN_CAP];
  uint8_t lhs_types[AIR_CIR_SCALAR_COLUMN_CAP], rhs_types[AIR_CIR_SCALAR_COLUMN_CAP];
  /* Cold identity/validation metadata, not language-owned node pointers. */
  uint32_t source_ids[AIR_CIR_SCALAR_COLUMN_CAP];
  unsigned count,cursor,started;
} AirCirScalarColumns;

static inline void air_cir_columns_init(AirCirScalarColumns *a) {
  a->count=0;
  a->cursor=0;
  a->started=0;
}

/* Return a stable 1-based slot ID within this batch, or 0 on rejection.
 * Producers finish before the consumer starts. IDs aren't global or wire IDs. */
static inline unsigned air_cir_columns_stage(AirCirScalarColumns *a,
                                             uint32_t order,uint32_t source,
                                             AirCirScalarBinaryOp op,AirType result) {
  unsigned n=a->count;
  if(n==AIR_CIR_SCALAR_COLUMN_CAP||a->started||!source||!order||
     (n&&a->orders[n-1]>=order)||(unsigned)op>=AIR_CIR_SCALAR_BINARY_COUNT||
     result!=AIR_I64)return 0;
  a->orders[n]=order;
  a->source_ids[n]=source;
  a->ops[n]=(uint8_t)op;
  a->result_types[n]=(uint8_t)result;
  a->count=n+1;
  return n+1;
}

/* Consume in source order without moving an instruction. Sites skipped by
 * original lowering do not block later sites. A mismatched source identity
 * or typed operand rejects just this slot and leaves the caller's AIR alone. */
static inline unsigned air_cir_columns_lower(AirCirScalarColumns *a,
                                             uint32_t order,uint32_t source,
                                             AirType lt,AirType rt,unsigned lhs,
                                             unsigned rhs,AirValue *out) {
  a->started=1;
  unsigned n=a->cursor;
  while(n<a->count&&a->orders[n]<order)++n;
  a->cursor=n;
  if(n==a->count||a->orders[n]!=order)return 0;
  a->cursor=n+1;
  if(a->source_ids[n]!=source||lt!=AIR_I64||rt!=AIR_I64||!lhs||!rhs)return 0;
  a->lhs[n]=lhs;
  a->rhs[n]=rhs;
  a->lhs_types[n]=(uint8_t)lt;
  a->rhs_types[n]=(uint8_t)rt;
  AirCirScalarBinary in={
    (AirCirScalarBinaryOp)a->ops[n], (AirType)a->result_types[n],
    (AirType)a->lhs_types[n], (AirType)a->rhs_types[n], a->lhs[n], a->rhs[n]
  };
  return air_cir_lower_scalar_binary(in,out)?n+1:0;
}
