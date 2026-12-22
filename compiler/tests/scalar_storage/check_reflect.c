/* Focused checks for the shared reflection/layout query in scalar_storage.h. */
#include "air/scalar_storage.h"
#include <stdio.h>

#define CHECK(x) do { if(!(x)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);return 1;} } while(0)

static const AirReflectType int_type = {
  .kind = AIR_REFLECT_INTEGER, .storage = AIR_STORAGE_SIGNED_INTEGER,
  .size = 4, .align = 4, .bits = 32,
};
static const AirReflectType uint_type = {
  .kind = AIR_REFLECT_INTEGER, .storage = AIR_STORAGE_UNSIGNED_INTEGER,
  .size = 4, .align = 4, .bits = 32, .flags = AIR_REFLECT_UNSIGNED,
};
static const AirReflectType double_type = {
  .kind = AIR_REFLECT_FLOAT, .storage = AIR_STORAGE_FLOAT,
  .size = 8, .align = 8, .bits = 64,
};
static const AirReflectType char_type = {
  .kind = AIR_REFLECT_INTEGER, .size = 1, .align = 1, .bits = 8,
};

static int check_scalars(void) {
  CHECK(air_reflect_type_valid(&int_type));
  CHECK(air_reflect_type_valid(&uint_type));
  CHECK(uint_type.storage == AIR_STORAGE_UNSIGNED_INTEGER);
  CHECK(air_reflect_type_valid(&double_type));
  CHECK(air_reflect_type_valid(&char_type));
  CHECK(air_reflect_pointer_stars(&int_type) == 0);
  CHECK(air_reflect_total_elements(&int_type) == 1);
  AirReflectType bad = int_type;
  bad.align = 3;
  CHECK(!air_reflect_type_valid(&bad));
  bad = int_type;
  bad.bits = 33;
  CHECK(!air_reflect_type_valid(&bad));
  AirReflectType vector = {.kind = AIR_REFLECT_VECTOR, .size = 16, .align = 16, .bits = 128};
  CHECK(air_reflect_type_valid(&vector));
  return 0;
}

static int check_arrays(void) {
  AirReflectType a3 = {.kind = AIR_REFLECT_ARRAY, .size = 12, .align = 4,
                       .element = &int_type, .count = 3, .stride = 4};
  CHECK(air_reflect_type_valid(&a3));
  CHECK(air_reflect_total_elements(&a3) == 3);
  AirReflectType a23 = {.kind = AIR_REFLECT_ARRAY, .size = 24, .align = 4,
                        .element = &a3, .count = 2, .stride = 12};
  CHECK(air_reflect_type_valid(&a23));
  CHECK(air_reflect_total_elements(&a23) == 6);
  AirReflectType bad = a3;
  bad.stride = 2;
  CHECK(!air_reflect_type_valid(&bad));
  bad = a3;
  bad.size = 16;
  CHECK(!air_reflect_type_valid(&bad));
  AirReflectType flex = {.kind = AIR_REFLECT_ARRAY, .align = 4, .flags = AIR_REFLECT_FLEXIBLE,
                         .element = &int_type, .stride = 4};
  CHECK(air_reflect_type_valid(&flex));
  CHECK(air_reflect_total_elements(&flex) == 0);
  return 0;
}

static int check_records(void) {
  static const AirReflectField point_fields[] = {
    {.name = "x", .type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32},
     .offset = 0},
    {.name = "y", .type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32},
     .offset = 4},
  };
  AirReflectType point = {.kind = AIR_REFLECT_STRUCT, .size = 8, .align = 4,
                          .fields = point_fields, .nfields = 2};
  CHECK(air_reflect_type_valid(&point));
  AirReflectField f;
  CHECK(air_reflect_member(&point, "y", &f) && f.offset == 4);
  CHECK(!air_reflect_member(&point, "z", &f));
  CHECK(!air_reflect_field(&point, "z"));

  static const AirReflectField union_fields[] = {
    {.name = "c", .type = {.kind = AIR_REFLECT_INTEGER, .size = 1, .align = 1, .bits = 8}},
    {.name = "d", .type = {.kind = AIR_REFLECT_FLOAT, .size = 8, .align = 8, .bits = 64}},
  };
  AirReflectType u = {.kind = AIR_REFLECT_UNION, .size = 8, .align = 8,
                      .fields = union_fields, .nfields = 2};
  CHECK(air_reflect_type_valid(&u));

  /* A member may not extend past the aggregate extent. Storage units may
     repeat offsets (bit-fields and anonymous members do), so overlap alone
     is not an error. */
  static const AirReflectField beyond[] = {
    {.name = "a", .type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32},
     .offset = 8},
  };
  AirReflectType bad = {.kind = AIR_REFLECT_STRUCT, .size = 8, .align = 4,
                        .fields = beyond, .nfields = 1};
  CHECK(!air_reflect_type_valid(&bad));
  bad.size = 16;
  CHECK(air_reflect_type_valid(&bad));

  /* Bit-fields: offset/width are inside the declared storage unit. */
  static const AirReflectField bits[] = {
    {.name = "a", .type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32},
     .offset = 0, .bit_offset = 0, .bit_width = 3},
    {.name = "b", .type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32},
     .offset = 0, .bit_offset = 3, .bit_width = 5},
  };
  AirReflectType bf = {.kind = AIR_REFLECT_STRUCT, .size = 4, .align = 4,
                       .fields = bits, .nfields = 2};
  CHECK(air_reflect_type_valid(&bf));
  AirReflectField one;
  CHECK(air_reflect_member(&bf, "b", &one) && one.bit_offset == 3 && one.bit_width == 5);
  AirReflectField bad_bit = bits[0];
  bad_bit.bit_width = 33;
  AirReflectType bad_bf = {.kind = AIR_REFLECT_STRUCT, .size = 4, .align = 4,
                           .fields = &bad_bit, .nfields = 1};
  CHECK(!air_reflect_type_valid(&bad_bf));
  /* An unnamed zero-width bit-field reserves no storage but is still a
     bit-field, not an ordinary member. */
  static const AirReflectField zero_width[] = {
    {.type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32},
     .offset = 4, .flags = AIR_REFLECT_FIELD_BITFIELD},
  };
  AirReflectType zw = {.kind = AIR_REFLECT_STRUCT, .size = 5, .align = 1,
                       .fields = zero_width, .nfields = 1};
  CHECK(air_reflect_type_valid(&zw));
  return 0;
}

static int check_self_reference(void) {
  /* Node.next points back at Node; validation must not follow it. */
  AirReflectType node = {.kind = AIR_REFLECT_STRUCT, .size = 16, .align = 8};
  AirReflectField fields[2] = {
    {.name = "value", .type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32}},
    {.name = "next", .type = {.kind = AIR_REFLECT_POINTER, .size = 8, .align = 8}},
  };
  fields[1].type.element = &node;
  fields[1].offset = 8;
  node.fields = fields;
  node.nfields = 2;
  CHECK(air_reflect_type_valid(&node));
  CHECK(air_reflect_pointer_stars(&fields[1].type) == 1);
  AirReflectType **pp = NULL;
  (void)pp;
  AirReflectType p = {.kind = AIR_REFLECT_POINTER, .size = 8, .align = 8, .element = &fields[1].type};
  CHECK(air_reflect_pointer_stars(&p) == 2);
  return 0;
}

static int check_abi(void) {
  AirReflectAbi abi;
  /* {double; int}: SSE then INTEGER. */
  static const AirReflectField d_i[] = {
    {.name = "d", .type = {.kind = AIR_REFLECT_FLOAT, .size = 8, .align = 8, .bits = 64}},
    {.name = "i", .type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32},
     .offset = 8},
  };
  AirReflectType t = {.kind = AIR_REFLECT_STRUCT, .size = 16, .align = 8,
                      .fields = d_i, .nfields = 2};
  CHECK(air_reflect_abi_words(&t, &abi) && abi.word[0] == 2 && abi.word[1] == 1);
  CHECK(!air_reflect_abi_memory(&t));
  /* {float; float} shares the first SSE eightbyte. */
  static const AirReflectField f_f[] = {
    {.name = "a", .type = {.kind = AIR_REFLECT_FLOAT, .size = 4, .align = 4, .bits = 32}},
    {.name = "b", .type = {.kind = AIR_REFLECT_FLOAT, .size = 4, .align = 4, .bits = 32},
     .offset = 4},
  };
  t = (AirReflectType){.kind = AIR_REFLECT_STRUCT, .size = 8, .align = 4,
                       .fields = f_f, .nfields = 2};
  CHECK(air_reflect_abi_words(&t, &abi) && abi.word[0] == 2 && abi.word[1] == 0);
  /* union {double; long long}: SSE conflicts with INTEGER, INTEGER wins. */
  static const AirReflectField du[] = {
    {.name = "d", .type = {.kind = AIR_REFLECT_FLOAT, .size = 8, .align = 8, .bits = 64}},
    {.name = "i", .type = {.kind = AIR_REFLECT_INTEGER, .size = 8, .align = 8, .bits = 64}},
  };
  t = (AirReflectType){.kind = AIR_REFLECT_UNION, .size = 8, .align = 8,
                       .fields = du, .nfields = 2};
  CHECK(air_reflect_abi_words(&t, &abi) && abi.word[0] == 1 && abi.word[1] == 0);
  /* A 16-byte vector is SSE + SSEUP. */
  AirReflectType v = {.kind = AIR_REFLECT_VECTOR, .size = 16, .align = 16, .bits = 128};
  CHECK(air_reflect_abi_words(&v, &abi) && abi.word[0] == 2 && abi.word[1] == 5);
  /* double[3] fills both words with SSE. */
  AirReflectType d3 = {.kind = AIR_REFLECT_ARRAY, .size = 24, .align = 8,
                       .element = &double_type, .count = 3, .stride = 8};
  CHECK(air_reflect_abi_memory(&d3));
  AirReflectType d2 = d3;
  d2.size = 16;
  d2.count = 2;
  CHECK(air_reflect_abi_words(&d2, &abi) && abi.word[0] == 2 && abi.word[1] == 2);
  /* A bit-field occupies its INTEGER eightbyte. */
  static const AirReflectField one_bit[] = {
    {.name = "b", .type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32},
     .bit_width = 3},
  };
  t = (AirReflectType){.kind = AIR_REFLECT_STRUCT, .size = 4, .align = 4,
                       .fields = one_bit, .nfields = 1};
  CHECK(air_reflect_abi_words(&t, &abi) && abi.word[0] == 1 && abi.word[1] == 0);
  /* Packed {char; int} is misaligned; ordinary {char; int} is not. */
  static const AirReflectField packed[] = {
    {.name = "c", .type = {.kind = AIR_REFLECT_INTEGER, .size = 1, .align = 1, .bits = 8}},
    {.name = "i", .type = {.kind = AIR_REFLECT_INTEGER, .size = 4, .align = 4, .bits = 32},
     .offset = 1},
  };
  t = (AirReflectType){.kind = AIR_REFLECT_STRUCT, .size = 5, .align = 1, .flags = AIR_REFLECT_PACKED,
                       .fields = packed, .nfields = 2};
  CHECK(air_reflect_abi_memory(&t));
  return 0;
}

static int check_declarations(void) {
  static const AirReflectType array = {.kind = AIR_REFLECT_ARRAY, .size = 16, .align = 4,
                                       .element = &int_type, .count = 4, .stride = 4};
  AirReflectDecl d = {.name = "values", .kind = AIR_DECL_PARAMETER, .type = array,
                      .location = AIR_LOCATION_FRAME, .location_value = -16};
  CHECK(air_reflect_decl_valid(&d));
  AirReflectDebugLocal local;
  CHECK(air_reflect_debug_local(&d, &local));
  CHECK(!local.pointer_stars && local.total_elements == 4 && local.legacy_offset == -16 &&
        !local.legacy_register);
  d.type = int_type;
  d.total_elements = 7;
  d.pointer_stars = 2;
  CHECK(air_reflect_decl_valid(&d) && air_reflect_debug_local(&d, &local) &&
        local.pointer_stars == 2 && local.total_elements == 7);
  d.name = NULL;
  CHECK(!air_reflect_decl_valid(&d) && !air_reflect_debug_local(&d, &local));
  d.name = "p";
  d.pointer_stars = 0;
  d.total_elements = 0;
  d.type = int_type;
  d.location = AIR_LOCATION_REGISTER;
  d.location_value = 5;
  CHECK(air_reflect_debug_local(&d, &local) && local.legacy_register == 5 &&
        !local.legacy_offset && local.total_elements == 1);
  return 0;
}

int main(void) {
  CHECK(!check_scalars());
  CHECK(!check_arrays());
  CHECK(!check_records());
  CHECK(!check_self_reference());
  CHECK(!check_abi());
  CHECK(!check_declarations());
  puts("SCALAR_REFLECT_QUERY_OK");
  return 0;
}
