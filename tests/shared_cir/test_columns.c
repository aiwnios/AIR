#include "air/cir_scalar_columns.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

int main(void) {
  AirCirScalarColumns a; AirValue v={.op=AIR_NOP,.imm=77};
  air_cir_columns_init(&a);
  assert(!air_cir_columns_stage(&a,0,1,AIR_CIR_SCALAR_ADD,AIR_I64));
  assert(!air_cir_columns_stage(&a,1,0,AIR_CIR_SCALAR_ADD,AIR_I64));
  assert(!air_cir_columns_stage(&a,1,1,AIR_CIR_SCALAR_ADD,AIR_U64));
  assert(!air_cir_columns_stage(&a,1,1,AIR_CIR_SCALAR_BINARY_COUNT,AIR_I64));
  for(unsigned i=1;i<=AIR_CIR_SCALAR_COLUMN_CAP;i++){
    assert(air_cir_columns_stage(&a,2*i,50+i,AIR_CIR_SCALAR_ADD,AIR_I64)==i);
    assert(!air_cir_columns_stage(&a,2*i,50+i,AIR_CIR_SCALAR_SUB,AIR_I64));
  }
  assert(!air_cir_columns_stage(&a,2*AIR_CIR_SCALAR_COLUMN_CAP+1,999,AIR_CIR_SCALAR_SUB,AIR_I64));
  /* Missing and skipped order, stale source ID, invalid input types, repeat. */
  assert(!air_cir_columns_lower(&a,1,51,AIR_I64,AIR_I64,1,2,&v));
  assert(!air_cir_columns_lower(&a,4,51,AIR_I64,AIR_I64,1,2,&v));
  assert(!air_cir_columns_lower(&a,6,53,AIR_U64,AIR_I64,1,2,&v));
  assert(!air_cir_columns_lower(&a,8,54,AIR_I64,AIR_I64,0,2,&v));
  assert(!air_cir_columns_lower(&a,8,54,AIR_I64,AIR_I64,1,2,&v));
  assert(v.op==AIR_NOP&&v.imm==77);
  for(unsigned i=5;i<=AIR_CIR_SCALAR_COLUMN_CAP;i++){
    assert(air_cir_columns_lower(&a,2*i,50+i,AIR_I64,AIR_I64,3*i,4*i,&v)==i);
    assert(v.op==AIR_ADD&&v.type==AIR_I64&&v.a==3*i&&v.b==4*i);
  }
  assert(!air_cir_columns_lower(&a,2*AIR_CIR_SCALAR_COLUMN_CAP+1,999,AIR_I64,AIR_I64,1,2,&v));
  air_cir_columns_init(&a);
  assert(!air_cir_columns_lower(&a,2,51,AIR_I64,AIR_I64,1,2,&v));
  assert(!air_cir_columns_stage(&a,1,1,AIR_CIR_SCALAR_ADD,AIR_I64));
  air_cir_columns_init(&a);
  assert(air_cir_columns_stage(&a,2,32767,AIR_CIR_SCALAR_SUB,AIR_I64)==1);
  assert(air_cir_columns_stage(&a,3,32768,AIR_CIR_SCALAR_MUL,AIR_I64)==2);
  assert(air_cir_columns_lower(&a,2,32767,AIR_I64,AIR_I64,3,4,&v)==1);
  assert(v.op==AIR_SUB&&v.a==3&&v.b==4);
  assert(!air_cir_columns_stage(&a,4,32769,AIR_CIR_SCALAR_AND,AIR_I64));
  assert(air_cir_columns_lower(&a,3,32768,AIR_I64,AIR_I64,7,9,&v)==2);
  assert(v.op==AIR_MUL&&v.a==7&&v.b==9);
  return 0;
}
