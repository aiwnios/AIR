#pragma once
#include "air/cir.h"

/* A source-typed PTRADD may preserve its existing machine-frame identity
 * without recovering an address chain. Never use a mutable slot, load or
 * cached value ID as the proof. Revalidate the actual current AIR operands;
 * produce only the exact modular addition inside the extant frame, without
 * making an escape, object extent, alias or memory-order assertion. */
static inline bool air_cir_frame_ptradd_offset(const AirCirNode *n,
    const AirFunction *f,unsigned a,unsigned b,uint64_t *result) {
  if(!n||!f||!f->v||!result||n->op!=AIR_CIR_OP_PTRADD||
     a>=f->nv||b>=f->nv||f->frame_size<=0)return false;
  AirCirType t=n->value_type;
  if(t.kind!=AIR_CIR_TY_PTR||t.bits!=64||t.size!=8||t.abi||
     t.addr_space!=AIR_CIR_AS_FLAT||(t.flags&~AIR_CIR_TF_UNSIGNED))return false;
  const AirValue *base=&f->v[a],*delta=&f->v[b];
  if(base->op!=AIR_FRAME_ADDR||base->type!=AIR_U64||base->symbol_kind||
     delta->op!=AIR_IMM||air_int_width(delta->type)!=64||delta->symbol_kind)
    return false;
  uint64_t limit=(unsigned)f->frame_size,min=UINT64_C(0)-limit;
  uint64_t off=base->imm,add=delta->imm;
  if(!off||off<min||(add>limit&&add<min))return false;
  /* Word arithmetic, including negative offsets, without host overflow.
   * Base/offset magnitudes are <= INT_MAX and sum must remain negative. */
  uint64_t sum=off+add;
  if(!sum||sum<min)return false;
  *result=sum;
  return true;
}
