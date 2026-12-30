/* Native TLS offsets carry ELF relocation identity through canonical SSA.
 * They are never literal integers. Reject other op/type/metadata shapes. */
#undef NDEBUG
#include "air/air.h"
#include "air/block_ssa_ir.h"
#include <assert.h>
#include <stdio.h>

static void check(AirSymbolKind kind) {
  AirValue v[] = {
    {.op=AIR_X64_ABS_ADDR32,.type=AIR_U64,.symbol_kind=kind,.aux=17},
    {.op=AIR_X64_SEG_LOAD,.type=AIR_U64,.a=0,.aux=8},
  };
  AirBlock b[] = {{.start=0,.end=2,.exit=AIR_RET,.result=1}};
  AirFunction f = {AIR_LITERAL(v,b),.is_aot=1};
  assert(air_valid(&f));
  AirSsa ssa;
  assert(air_ssa_build(&f,&ssa));
  assert(air_ssa_verify(&ssa));
  assert(!air_ssa_is_literal(&ssa,1));
  AirFunction out;
  assert(air_ssa_destroy(&ssa,&out));
  assert(air_valid(&out));
  unsigned count=0;
  for(unsigned i=0;i<out.nv;i++) if(out.v[i].symbol_kind!=AIR_SYMBOL_NONE){
    const AirValue *x=out.v+i;
    assert(x->symbol_kind==kind&&x->op==AIR_X64_ABS_ADDR32&&
           x->type==AIR_U64&&x->aux==17&&!x->imm);
    count++;
  }
  assert(count==1);
  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);

  AirValue good=v[0];
  v[0].op=AIR_IMM;assert(!air_valid(&f));v[0]=good;
  v[0].type=AIR_I64;assert(!air_valid(&f));v[0]=good;
  v[0].imm=1;assert(!air_valid(&f));v[0]=good;
  v[0].aux=-1;assert(!air_valid(&f));v[0]=good;
  v[0].symbol_id=4;assert(!air_valid(&f));v[0]=good;
  v[0].a=1;assert(!air_valid(&f));v[0]=good;
  f.is_aot=0;assert(!air_valid(&f));f.is_aot=1;
  v[0].symbol_kind=AIR_SYMBOL_WASM_TABLE;assert(!air_valid(&f));
  v[0]=good;assert(air_valid(&f));
}
int main(void){
  check(AIR_SYMBOL_X64_TLS_TPOFF);
  check(AIR_SYMBOL_X64_TLS_GOTTPOFF);
  puts("x64 TLS native relocation provenance: ok");
  return 0;
}
