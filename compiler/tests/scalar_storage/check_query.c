#include "air/scalar_storage.h"
#include <limits.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if(!(x)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);return 1;} } while(0)

typedef struct { AirValue ops[2]; unsigned n; } TruthProbe;
static unsigned truth_emit(void *ctx,AirValue v) {
  TruthProbe *p=ctx;
  if(p->n<2)p->ops[p->n]=v;
  return p->n++;
}
static int check_truth(AirType operand,AirType result,AirOp compare) {
  TruthProbe p={0};
  CHECK(air_lower_scalar_truth(&p,truth_emit,operand,result,31)==1&&p.n==2);
  CHECK(p.ops[0].op==AIR_IMM&&p.ops[0].type==operand&&!p.ops[0].imm);
  CHECK(p.ops[1].op==compare&&p.ops[1].type==result&&p.ops[1].aux==AIR_CC_NE);
  CHECK(p.ops[1].a==31&&!p.ops[1].b); /* Zero is also a valid value ID. */
  return 0;
}

int main(void) {
  CHECK(!check_truth(AIR_I64,AIR_I64,AIR_ICMP));
  CHECK(!check_truth(AIR_U64,AIR_U64,AIR_ICMP));
  CHECK(!check_truth(AIR_F32,AIR_U64,AIR_FCMP));
  CHECK(!check_truth(AIR_F64,AIR_I64,AIR_FCMP));
  AirIntegerStorage s;
  for(unsigned n=1;n<=8;n*=2) {
    CHECK(air_query_integer_storage(AIR_STORAGE_SIGNED_INTEGER,n*8,n,0,&s));
    CHECK(s.kind==AIR_STORAGE_SIGNED_INTEGER&&s.bytes==n&&!s.alignment);
    CHECK(air_integer_storage_load_aux(s)==(n|16)&&air_integer_storage_store_aux(s)==n);
    CHECK(air_query_integer_storage(AIR_STORAGE_UNSIGNED_INTEGER,n*8,n,n,&s));
    CHECK(s.kind==AIR_STORAGE_UNSIGNED_INTEGER&&s.bytes==n&&s.alignment==n);
    CHECK(air_integer_storage_load_aux(s)==n&&air_integer_storage_store_aux(s)==n);
  }
  CHECK(air_query_integer_storage(AIR_STORAGE_SIGNED_INTEGER,16,2,1,&s));
  CHECK(s.alignment==1&&air_integer_storage_load_aux(s)==18);
  CHECK(air_query_integer_storage(AIR_STORAGE_SIGNED_INTEGER,16,2,64,&s));
  CHECK(s.alignment==64&&air_integer_storage_load_aux(s)==18);

  /* The physical word tag and source signedness are independent. */
  for(unsigned n=1;n<=4;n*=2) {
    AirValue sx=air_integer_extend_bytes(42,n,1,AIR_I64);
    AirValue zx=air_integer_extend_bytes(0,n,0,AIR_I64);
    AirValue ux=air_integer_extend_bytes(17,n,0,AIR_U64);
    CHECK(sx.op==AIR_SEXT&&sx.type==AIR_I64&&sx.a==42&&sx.aux==(int)n);
    CHECK(zx.op==AIR_ZEXT&&zx.type==AIR_I64&&!zx.a&&zx.aux==(int)n);
    CHECK(ux.op==AIR_ZEXT&&ux.type==AIR_U64&&ux.a==17&&ux.aux==(int)n);
    CHECK(!sx.b&&!sx.c&&!sx.imm&&!sx.line&&!sx.debug_location);
  }

  unsigned char saved[sizeof s];memcpy(saved,&s,sizeof s);
  CHECK(!air_query_integer_storage(AIR_STORAGE_UNSUPPORTED,64,8,8,&s));
  CHECK(!air_query_integer_storage((AirStorageKind)99,64,8,8,&s));
  CHECK(!air_query_integer_storage(AIR_STORAGE_SIGNED_INTEGER,9,2,2,&s));
  CHECK(!air_query_integer_storage(AIR_STORAGE_UNSIGNED_INTEGER,64,16,8,&s));
  CHECK(!air_query_integer_storage(AIR_STORAGE_SIGNED_INTEGER,16,1,1,&s));
  CHECK(!air_query_integer_storage(AIR_STORAGE_SIGNED_INTEGER,32,4,3,&s));
  CHECK(!air_query_integer_storage(AIR_STORAGE_SIGNED_INTEGER,0,0,1,&s));
  CHECK(!air_query_integer_storage(AIR_STORAGE_UNSIGNED_INTEGER,UINT_MAX,UINT_MAX,0,&s));
  CHECK(!air_query_integer_storage(AIR_STORAGE_SIGNED_INTEGER,32,4,4,NULL));
  CHECK(!memcmp(&s,saved,sizeof s));
  puts("SCALAR_STORAGE_QUERY_OK");
  return 0;
}
