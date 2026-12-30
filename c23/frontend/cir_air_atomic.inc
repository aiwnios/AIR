#include "air/atomic_rmw.h"

/* C23 atomics strengthen legal C memory orders to seq_cst. AMD64 provides
   aligned non-tearing loads, and XCHG/locked RMW operations serialize stores.
   Use explicit memory barrier ops for loads and exchange, preserving widths
   and avoiding unintended read-modify-write on const data. Fences are opaque. */
static unsigned asize(Fn *s,CirType t,bool fp_ok){
  bool floating=fp_ok&&t.kind==CIR_FLOAT&&(t.bits==32||t.bits==64);
  if(t.align<t.size || (t.kind!=CIR_INT&&t.kind!=CIR_PTR&&!floating) ||
     (t.kind==CIR_INT&&!(t.flags&CIR_BOOL)&&t.bits!=t.size*8))
    fe_error(s->at,"unsupported scalar atomic size, type or alignment");
  return mem_width(s,t);
}
static unsigned aload(Fn *s,CirType t,unsigned address){
  if(s->target!=CIR_TARGET_X86_64)
    fe_error(s->at,"scalar atomic load is not supported for this target");
  unsigned n=asize(s,t,true);
  unsigned old=put(s,AIR_X64_ATOMIC_LOAD,AIR_U64,address,0,(int)n,0);
  return fp(t)?put(s,AIR_BITCAST_I2F,word(s,t),old,0,0,0):normalize(s,old,t);
}
static unsigned axchg(Fn *s,CirType t,unsigned address,unsigned value){
  if(s->target!=CIR_TARGET_X86_64)
    fe_error(s->at,"scalar atomic store/exchange is not supported for this target");
  unsigned n=asize(s,t,true);
  if(fp(t))value=put(s,AIR_BITCAST_F2I,AIR_U64,value,0,0,0);
  else if(air_int_width(s->f.v[value].type)==32)
    value=put(s,AIR_ZEXT,AIR_U64,value,0,4,0);
  /* x86 instructions accept ordinary allocated operands: there is no need
     to pin R10/R11 across other operations such as ELF TLS helper calls. */
  unsigned old=put(s,AIR_X64_ATOMIC_EXCHANGE,AIR_U64,address,value,(int)n,0);
  return fp(t)?put(s,AIR_BITCAST_I2F,word(s,t),old,0,0,0):normalize(s,old,t);
}
static unsigned lower_atomic(Fn *s,const CirInst *i,unsigned a,unsigned b){
  if(i->imm==C_ATOMIC_THREAD_FENCE || i->imm==C_ATOMIC_SIGNAL_FENCE){
    if(s->target!=CIR_TARGET_X86_64)
      fe_error(s->at,"atomic fence is not supported for this target");
    native_fragment(s,i->imm==C_ATOMIC_THREAD_FENCE?
      AIR_X64_FRAGMENT_THREAD_FENCE:AIR_X64_FRAGMENT_SIGNAL_FENCE);
    return 0;
  }
  if(i->imm==C_ATOMIC_LOAD)return aload(s,i->type,a);
  if(i->imm==C_ATOMIC_EXCHANGE)return axchg(s,i->type,a,b);
  unsigned width=asize(s,i->type,false);
  if(i->imm==C_ATOMIC_COMPARE){
    unsigned desired=get(s,(CirId)i->hi);
    if(air_int_width(s->f.v[b].type)==32)b=put(s,AIR_ZEXT,AIR_U64,b,0,4,0);
    if(air_int_width(s->f.v[desired].type)==32)desired=put(s,AIR_ZEXT,AIR_U64,desired,0,4,0);
    unsigned old=put(s,AIR_ATOMIC_CAS,AIR_U64,a,b,(int)width,0);
    s->f.v[old].c=desired;
    return normalize(s,old,i->type);
  }
  if(air_int_width(s->f.v[b].type)==32)b=put(s,AIR_ZEXT,AIR_U64,b,0,4,0);
  AirRmwOp op;
  switch(i->imm){
  case C_ATOMIC_ADD: op=AIR_RMW_ADD;break;
  case C_ATOMIC_SUB: op=AIR_RMW_SUB;break;
  case C_ATOMIC_AND: op=AIR_RMW_AND;break;
  case C_ATOMIC_OR:  op=AIR_RMW_OR;break;
  case C_ATOMIC_XOR: op=AIR_RMW_XOR;break;
  default: fe_error(s->at,"unknown CIR atomic RMW operation");
  }
  AirValue value;
  if(!air_rmw_value(AIR_U64,a,b,(AirRmw){op,width,!uns(i->type)},&value))
    fe_error(s->at,"unsupported scalar atomic size, type or alignment");
  return normalize(s,cir_emit_scalar(s,value),i->type);
}
