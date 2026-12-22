/* Regression check for the recursive AirReflectRegistry type graph.
 *
 * A struct with pointers back to itself is a cyclic descriptor graph. The
 * depth-limited registration walk must memoize descriptors: without it the
 * same cached descriptor is registered once per path, which grows
 * exponentially (4^8 copies of the struct at the depth-16 bound) and made
 * aircc use tens of GB on large translation units. */
#include "air/reflect.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if(!(x)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);return 1;} } while(0)

int main(void) {
  AirReflectRegistry reg;
  air_reflect_init(&reg);
  AirReflectField fields[4];
  AirReflectType node = {
    .kind = AIR_REFLECT_STRUCT, .size = 32, .align = 8,
    .fields = fields, .nfields = 4,
  };
  for (unsigned i = 0; i < 4; ++i)
    fields[i] = (AirReflectField){
      .name = "p", .offset = i * 8,
      .type = {.kind = AIR_REFLECT_POINTER, .size = 8, .align = 8, .element = &node},
    };
  AirReflectTypeId id = air_reflect_register_type_desc(&reg, "node", &node);
  CHECK(id != AIR_REFLECT_TYPE_NONE);
  /* The struct plus its four distinct pointer descriptors. Without a memo
   * the walk registers hundreds of thousands of duplicate entries. */
  CHECK(reg.type_count <= 16);
  for (size_t i = 0; i < reg.member_count; ++i)
    CHECK(reg.members[i].type_id <= reg.type_count);
  /* A second registration shares the whole nested graph (only one new root
   * entry) and reuses the interned name. */
  size_t types = reg.type_count, strings = reg.str_len;
  AirReflectTypeId again = air_reflect_register_type_desc(&reg, "node", &node);
  CHECK(again != AIR_REFLECT_TYPE_NONE && again != id);
  CHECK(reg.type_count == types + 1);
  CHECK(reg.str_len == strings);
  /* Consumers read the same graph through the serialized sidecar: the
   * deduplicated IDs, the member links and the cycle must survive a
   * round trip unchanged. */
  uint8_t *wire = NULL;
  size_t wire_len = 0;
  CHECK(air_reflect_encode_section(&reg, &wire, &wire_len) && wire && wire_len);
  AirReflectRegistry round;
  air_reflect_init(&round);
  CHECK(air_reflect_decode_section(&round, wire, wire_len));
  free(wire);
  CHECK(round.type_count == reg.type_count && round.member_count == reg.member_count);
  const AirReflectMember *m = air_reflect_find_member(&round, id, "p");
  CHECK(m);
  const AirReflectTypeEntry *pt = air_reflect_find_type_by_id(&round, m->type_id);
  CHECK(pt && pt->kind == AIR_REFLECT_POINTER && pt->element_type == id);

  /* Code-address lookup is indexed: the first owner wins for duplicate
   * addresses, misses are NULL, and the index survives a round trip. */
  CHECK(air_reflect_add_func(&reg, "first", 0, NULL, 0, 0x1000,
                             AIR_REFLECT_ABI_KIND_SYSV_AMD64, 0));
  CHECK(air_reflect_add_func(&reg, "second", 0, NULL, 0, 0x2000,
                             AIR_REFLECT_ABI_KIND_SYSV_AMD64, 0));
  CHECK(air_reflect_add_func(&reg, "dup", 0, NULL, 0, 0x1000,
                             AIR_REFLECT_ABI_KIND_SYSV_AMD64, 0));
  const AirReflectFunc *fa = air_reflect_find_func_by_addr(&reg, 0x1000);
  CHECK(fa && fa->addr == 0x1000 && !strcmp(fa->name, "first"));
  CHECK(air_reflect_find_func_by_addr(&reg, 0x2000) != NULL);
  CHECK(!air_reflect_find_func_by_addr(&reg, 0x3000));
  CHECK(!air_reflect_find_func_by_addr(&reg, 0));
  uint8_t *wire2 = NULL;
  size_t wire2_len = 0;
  CHECK(air_reflect_encode_section(&reg, &wire2, &wire2_len));
  AirReflectRegistry round2;
  air_reflect_init(&round2);
  CHECK(air_reflect_decode_section(&round2, wire2, wire2_len));
  free(wire2);
  fa = air_reflect_find_func_by_addr(&round2, 0x1000);
  CHECK(fa && !strcmp(fa->name, "first"));
  CHECK(air_reflect_find_func_by_addr(&round2, 0x2000) != NULL);
  CHECK(!air_reflect_find_func_by_addr(&round2, 0x3000));
  air_reflect_free(&round2);

  air_reflect_free(&round);
  air_reflect_free(&reg);
  puts("cyclic registry graph registered once");
  return 0;
}
