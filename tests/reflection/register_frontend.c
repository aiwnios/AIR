/* Exercise the C frontend adapter directly. Type objects have TU lifetime. */
#include "../../c23/frontend/fe.h"
#include "air/reflect.h"
#include <stdio.h>
#include <stdlib.h>

const AirReflectRegistry *fe_reflect_registry(void);
void *fe_alloc(size_t n) { void *p=calloc(1,n); if (!p) abort(); return p; }
bool fe_semantic_failed(void) { return false; }
_Noreturn void fe_error(SrcLoc loc,const char *fmt,...) { (void)loc; (void)fmt; abort(); }

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr,"failed at line %d: %s\n",__LINE__,#expr); return 1; } } while (0)
static AirReflectTypeId named_pointer(Type *p,const char *name) {
  Var decl={.kind=V_TYPEDEF,.name=name,.type=p};
  fe_reflect_declaration(&decl);
  const AirReflectTypeEntry *entry=air_reflect_find_type(fe_reflect_registry(),name);
  return entry && entry->kind==AIR_REFLECT_POINTER ? entry->element_type : 0;
}
int main(void) {
  /* Even an ON library must not collect during a normal compile. */
  FeTypeTag plain_tag={.name="Default"};
  Type plain={.kind=TY_STRUCT,.tag=&plain_tag,.size=4,.bits=32,.align=4};
  Var decl={.kind=V_TYPEDEF,.name="Default",.type=&plain};
  fe_reflect_record(&plain,(SrcLoc){0});
  fe_reflect_declaration(&decl);
  CHECK(!fe_reflect_registry());
  fe_reflect_start();
  Type integer={.kind=TY_INT,.size=4,.bits=32,.align=4};
  Field member={.name="v",.type=&integer};
  FeTypeTag record_tag={.name="Tag"};
  Type record={.kind=TY_STRUCT,.tag=&record_tag,.incomplete=true,.align=1};
  Type prior={.kind=TY_PTR,.size=8,.align=8,.base=&record};
  unsigned lanes[2];
  CHECK(fe_reflect_abi(&prior,lanes)); /* Capture incomplete pointee only. */
  record.incomplete=false; record.size=4; record.bits=32; record.align=4; record.fields=&member;
  fe_reflect_record(&record,(SrcLoc){0});
  const AirReflectRegistry *reg=fe_reflect_registry();
  const AirReflectTypeEntry *tag=air_reflect_find_type(reg,"Tag");
  CHECK(tag); AirReflectTypeId record_id=tag->id;
  Type pointer[32]; size_t start=reg->type_count;
  for (int i=0;i<32;++i) {
    pointer[i]=prior;
    char name[16]; snprintf(name,sizeof name,"Ptr%d",i);
    CHECK(named_pointer(&pointer[i],name)==record_id);
  }
  CHECK(reg->type_count==start+32);
  AirReflectTypeId inc=named_pointer(&prior,"Earlier");
  CHECK(inc && inc!=record_id);
  CHECK(air_reflect_find_type_by_id(reg,inc)->flags & AIR_REFLECT_INCOMPLETE);
  Type inner=record, pinner=prior;
  Field inner_member={.name="different",.type=&integer};
  inner.fields=&inner_member; pinner.base=&inner;
  fe_reflect_record(&inner,(SrcLoc){0});
  AirReflectTypeId shadow=named_pointer(&pinner,"Inner");
  CHECK(shadow && shadow!=record_id && air_reflect_find_member(reg,shadow,"different"));
  CHECK(!air_reflect_find_member(reg,shadow,"v") && air_reflect_find_member(reg,record_id,"v"));
  return 0;
}
