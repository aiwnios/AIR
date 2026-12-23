#include "air/reflect.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "line %d: %s\n", __LINE__, #test); return 1; } } while (0)

static AirReflectTypeId target(const AirReflectRegistry *r, AirReflectTypeId root,
                               const char *member, unsigned offset) {
  const AirReflectMember *m = air_reflect_find_member(r, root, member);
  if (!m || m->offset != offset) return 0;
  const AirReflectTypeEntry *p = air_reflect_find_type_by_id(r, m->type_id);
  return p && p->kind == AIR_REFLECT_POINTER ? p->element_type : 0;
}

static int check_cycle(const AirReflectRegistry *r, AirReflectTypeId left) {
  AirReflectTypeId right = target(r, left, "x", 0);
  CHECK(right && right != left);
  CHECK(target(r, left, "y", 8) == right);
  CHECK(target(r, left, "z", 16) == right);
  CHECK(target(r, right, "a", 0) == left);
  CHECK(target(r, right, "b", 8) == left);
  return 0;
}

int main(void) {
  AirReflectRegistry r, copy;
  air_reflect_init(&r);
  AirReflectField l[3] = {{.name="x"}, {.name="y"}, {.name="z"}};
  AirReflectField q[2] = {{.name="a"}, {.name="b"}};
  AirReflectType left = {.kind=AIR_REFLECT_STRUCT, .fields=l, .nfields=3, .size=24, .align=8};
  AirReflectType right = {.kind=AIR_REFLECT_STRUCT, .fields=q, .nfields=2, .size=16, .align=8};
  AirReflectType ptr = {.kind=AIR_REFLECT_POINTER, .size=8, .align=8};
  ptr.element = &right;
  for (unsigned i=0; i<3; ++i) { l[i].type=ptr; l[i].offset=8*i; }
  ptr.element = &left;
  for (unsigned i=0; i<2; ++i) { q[i].type=ptr; q[i].offset=8*i; }
  AirReflectTypeId root = air_reflect_register_type_desc(&r, "Left", &left);
  fprintf(stderr, "cycle: %zu types, %zu members\n", r.type_count, r.member_count);
  CHECK(root && r.type_count == 7 && r.member_count == 5);
  CHECK(check_cycle(&r,root)==0);

  /* Descriptor addresses and tag spellings may be reused across calls.
   * An incomplete/complete pair and two anonymous roots must stay distinct. */
  AirReflectType tag = {.kind=AIR_REFLECT_STRUCT};
  AirReflectTypeId forward = air_reflect_register_type_desc(&r, "Tag", &tag);
  tag.size=4; tag.align=4;
  AirReflectTypeId complete = air_reflect_register_type_desc(&r, "Tag", &tag);
  AirReflectTypeId anon1 = air_reflect_register_type_desc(&r, "", &tag);
  AirReflectTypeId anon2 = air_reflect_register_type_desc(&r, "", &tag);
  CHECK(forward && complete && forward!=complete && anon1 && anon2 && anon1!=anon2);
  CHECK(air_reflect_find_type_by_id(&r, forward)->byte_size==0);
  CHECK(air_reflect_find_type_by_id(&r, complete)->byte_size==4);

  /* No fixed recursion limit truncates a valid graph. Force queue growth. */
  AirReflectType chain[65] = {{.kind=AIR_REFLECT_STRUCT, .size=4, .align=4}};
  for (unsigned i=1;i<65;++i) { chain[i]=ptr; chain[i].element=&chain[i-1]; }
  AirReflectTypeId id=air_reflect_register_type_desc(&r, "Chain", &chain[64]);
  for (unsigned i=0;i<64;++i) {
    const AirReflectTypeEntry *te=air_reflect_find_type_by_id(&r,id);
    CHECK(te && te->kind==AIR_REFLECT_POINTER); id=te->element_type;
  }
  CHECK(id && air_reflect_find_type_by_id(&r,id)->byte_size==4);
  uint8_t *bytes=NULL; size_t len=0;
  CHECK(air_reflect_encode_section(&r,&bytes,&len));
  air_reflect_init(&copy);
  CHECK(air_reflect_decode_section(&copy,bytes,len));
  free(bytes);
  air_reflect_free(&r);
  CHECK(check_cycle(&copy, root)==0);
  air_reflect_free(&copy);
  return 0;
}
