#include "air/cir_scalar.h"
/* The descriptor checks must run in Release builds too. */
#undef NDEBUG
#include <assert.h>

int main(void) {
  const AirOp expected[] = {AIR_ADD, AIR_SUB, AIR_MUL, AIR_AND, AIR_OR, AIR_XOR};
  for (unsigned j = 0; j < AIR_CIR_SCALAR_BINARY_COUNT; ++j) {
    AirCirScalarBinary in = {(AirCirScalarBinaryOp)j,AIR_I64,AIR_I64,AIR_I64,17,9};
    AirValue v;
    assert(air_cir_lower_scalar_binary(in,&v));
    assert(v.op==expected[j]&&v.type==AIR_I64&&v.a==17&&v.b==9&&
           !v.c&&!v.aux&&!v.imm&&!v.line&&!v.debug_location);
  }
  AirCirScalarBinary in = {AIR_CIR_SCALAR_ADD, AIR_I64, AIR_I64, AIR_I64, 17, 9};
  AirValue v = {.op=AIR_NOP,.imm=19};
  in.lhs_type=AIR_U64; assert(!air_cir_lower_scalar_binary(in,&v));
  in.lhs_type=AIR_I64; in.result=AIR_I32; assert(!air_cir_lower_scalar_binary(in,&v));
  in.result=AIR_I64; in.rhs_type=AIR_F64; assert(!air_cir_lower_scalar_binary(in,&v));
  in.rhs_type=AIR_I64; in.lhs=0; assert(!air_cir_lower_scalar_binary(in,&v));
  in.lhs=17; in.op=AIR_CIR_SCALAR_BINARY_COUNT; assert(!air_cir_lower_scalar_binary(in,&v));
  assert(v.op==AIR_NOP&&v.imm==19);
  return 0;
}
