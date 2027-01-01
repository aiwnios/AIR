/* Exercise the actual frontend ABI transfer proof with typed AIR values. */
#undef NDEBUG
#include "air/block_ir.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The proof's only frontend-owned inputs. All operand/effect decisions
 * are from the same implementation included by cir_air.c. */
typedef struct {
  AirFunction f;
  unsigned nabi_homes, has_frame_address;
  struct {unsigned raw, root; int limit;} abi_homes[1];
} Fn;
#include "../../c23/frontend/cir_air_abi_transfer.inc"

static void test_admission(void) {
  /* Ordinary ops share the whitelist, not the memory-specific mode gate. */
  static const AirOp ordinary[] = {
    AIR_NOP,AIR_IMM,AIR_ARG,AIR_FRAME_ADDR,AIR_COPY,AIR_ADD,AIR_SUB,AIR_MUL,
    AIR_AND,AIR_OR,AIR_XOR,AIR_SHL,AIR_SHR,AIR_SAR,AIR_ICMP,AIR_SELECT,
    AIR_SEXT,AIR_ZEXT,AIR_BITCAST_F2I,AIR_BITCAST_I2F,AIR_LOAD,AIR_STORE,
    AIR_V128_LOAD,AIR_V128_STORE,AIR_CALL
  };
  AirValue v={.type=AIR_U64}; AirFunction f={.v=&v,.nv=1};
  for(unsigned i=0;i<sizeof ordinary/sizeof *ordinary;i++){
    v.op=ordinary[i];v.aux=0;
    assert(abi_transfer_body(&f));
  }
  v.op=AIR_MEMORY;
  v.aux=air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0); assert(abi_transfer_body(&f));
  v.aux=air_memory_aux(AIR_MEM_FILL_BYTE,0); assert(!abi_transfer_body(&f));
  v.aux=air_memory_aux(AIR_MEM_COMPARE_DIFFERENT,0); assert(!abi_transfer_body(&f));
  v.op=AIR_RAW_ASM; assert(!abi_transfer_body(&f));
  v.op=AIR_ATOMIC_RMW; assert(!abi_transfer_body(&f));
}

static void test_typed_forwarding(int escape) {
  AirValue v[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32},
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=3},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=1,.aux=8},
    {.op=AIR_STORE,.type=AIR_U64,.a=4,.b=2,.aux=8},
    {.op=AIR_CALL,.type=AIR_U64,.aux=0},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8},
    {.op=AIR_LOAD,.type=AIR_U64,.a=4,.aux=8},
    {.op=AIR_ADD,.type=AIR_U64,.a=8,.b=9}
  }, original[sizeof v/sizeof *v];
  AirBlock b={.end=sizeof v/sizeof *v,.exit=AIR_RET,.result=10};
  AirCall call={.is_short=1};
  AirCallArg arg={.val=0};
  uint8_t abi[2]={0};
  Fn s={.f={.v=v,.nv=sizeof v/sizeof *v,.block=&b,.nb=1,
            .frame_size=32,.argc=2,.param_f64=abi,.calls=&call,.ncalls=1},
        .nabi_homes=1,.abi_homes={{0,0,-16}}};
  if(escape){call.nargs=1;s.f.call_args=&arg;s.f.ncall_args=1;}
  memcpy(original,v,sizeof v);
  forward_abi_transfers(&s);
  if(escape) assert(!memcmp(v,original,sizeof v));
  else {
    assert(v[5].op==AIR_NOP && v[6].op==AIR_NOP);
    assert(v[8].op==AIR_COPY && v[8].a==1);
    assert(v[9].op==AIR_COPY && v[9].a==2);
  }
}
int main(void){
  test_admission();
  test_typed_forwarding(0);
  test_typed_forwarding(1);
  puts("ABI transfer typed admission/forwarding/refusal passed");
}
