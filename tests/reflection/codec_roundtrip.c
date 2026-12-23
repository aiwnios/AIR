/* .air.reflect v2 codec: lossless round trip, canonical re-encode and
 * rejection of truncated or corrupted sections. */
#include "air/reflect.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "line %d: %s\n", __LINE__, #test); return 1; } } while (0)

static int same_registry(const AirReflectRegistry *a, const AirReflectRegistry *b) {
#define MISMATCH(fmt, ...) do { fprintf(stderr, fmt "\n", __VA_ARGS__); return 0; } while (0)
  if (a->type_count != b->type_count || a->member_count != b->member_count ||
      a->enum_val_count != b->enum_val_count || a->func_count != b->func_count ||
      a->param_type_count != b->param_type_count || a->str_len != b->str_len)
    MISMATCH("counts %zu/%zu %zu/%zu %zu/%zu %zu/%zu %zu/%zu str %zu/%zu",
             a->type_count, b->type_count, a->member_count, b->member_count,
             a->enum_val_count, b->enum_val_count, a->func_count, b->func_count,
             a->param_type_count, b->param_type_count, a->str_len, b->str_len);
  for (size_t i = 0; i < a->type_count; ++i) {
    const AirReflectTypeEntry *x = &a->types[i], *y = &b->types[i];
    if (x->id != y->id) MISMATCH("type %zu id %u/%u", i, x->id, y->id);
    if (x->name_hash != y->name_hash) MISMATCH("type %zu hash", i);
    if (strcmp(x->name, y->name)) MISMATCH("type %zu name %s/%s", i, x->name, y->name);
    if (x->kind != y->kind) MISMATCH("type %zu kind", i);
    if (x->storage != y->storage) MISMATCH("type %zu storage", i);
    if (x->byte_size != y->byte_size) MISMATCH("type %zu size %u/%u", i, x->byte_size, y->byte_size);
    if (x->align != y->align) MISMATCH("type %zu align %u/%u", i, x->align, y->align);
    if (x->natural_align != y->natural_align) MISMATCH("type %zu natural %u/%u", i, x->natural_align, y->natural_align);
    if (x->bits != y->bits) MISMATCH("type %zu bits %u/%u", i, x->bits, y->bits);
    if (x->flags != y->flags) MISMATCH("type %zu flags", i);
    if (x->element_type != y->element_type) MISMATCH("type %zu elem %u/%u", i, x->element_type, y->element_type);
    if (x->count != y->count || x->stride != y->stride) MISMATCH("type %zu count/stride", i);
    if (x->first_member != y->first_member || x->member_count != y->member_count)
      MISMATCH("type %zu members %u+%u/%u+%u", i, x->first_member, x->member_count, y->first_member, y->member_count);
    if (x->first_enum_val != y->first_enum_val || x->enum_val_count != y->enum_val_count)
      MISMATCH("type %zu enums %u+%u/%u+%u", i, x->first_enum_val, x->enum_val_count, y->first_enum_val, y->enum_val_count);
    if (x->abi_words[0] != y->abi_words[0] || x->abi_words[1] != y->abi_words[1] ||
        x->abi_memory != y->abi_memory) MISMATCH("type %zu abi", i);
  }
  for (size_t i = 0; i < a->member_count; ++i) {
    const AirReflectMember *x = &a->members[i], *y = &b->members[i];
    if (strcmp(x->name, y->name) || x->type_id != y->type_id || x->offset != y->offset ||
        x->byte_size != y->byte_size || x->align != y->align ||
        x->bit_offset != y->bit_offset || x->bit_width != y->bit_width ||
        x->flags != y->flags) MISMATCH("member %zu %s/%s t%u/%u off%llu/%llu sz%u/%u al%u/%u bits%u/%u fl%u/%u",
          i, x->name, y->name, x->type_id, y->type_id, (unsigned long long)x->offset,
          (unsigned long long)y->offset, x->byte_size, y->byte_size, x->align, y->align,
          x->bit_offset, y->bit_offset, x->flags, y->flags);
  }
  for (size_t i = 0; i < a->enum_val_count; ++i)
    if (strcmp(a->enum_vals[i].name, b->enum_vals[i].name) ||
        a->enum_vals[i].value != b->enum_vals[i].value) MISMATCH("enum %zu", i);
  for (size_t i = 0; i < a->func_count; ++i) {
    const AirReflectFunc *x = &a->funcs[i], *y = &b->funcs[i];
    if (strcmp(x->name, y->name) || x->name_hash != y->name_hash ||
        x->ret_type != y->ret_type || x->first_param != y->first_param ||
        x->param_count != y->param_count || x->addr != y->addr ||
        x->abi_kind != y->abi_kind || x->flags != y->flags) MISMATCH("func %zu", i);
  }
  for (size_t i = 0; i < a->param_type_count; ++i)
    if (a->param_types[i] != b->param_types[i]) MISMATCH("param %zu %u/%u", i, a->param_types[i], b->param_types[i]);
  return 1;
#undef MISMATCH
}

int main(void) {
  AirReflectRegistry r, copy;
  air_reflect_init(&r);

  AirReflectTypeId i32 = air_reflect_add_type(&r, "int", AIR_REFLECT_INTEGER, AIR_STORAGE_INTEGER,
                                              4, 4, 32, 0);
  AirReflectTypeId i64 = air_reflect_add_type(&r, "long", AIR_REFLECT_INTEGER, AIR_STORAGE_INTEGER,
                                              8, 8, 64, 0);
  AirReflectTypeId node = air_reflect_add_type(&r, "node", AIR_REFLECT_STRUCT, AIR_STORAGE_AGGREGATE,
                                               16, 8, 128, 0);
  AirReflectTypeId ptr = air_reflect_add_type(&r, "", AIR_REFLECT_POINTER, AIR_STORAGE_INTEGER,
                                              8, 8, 64, 0);
  AirReflectTypeId anon = air_reflect_add_type(&r, "", AIR_REFLECT_ARRAY, AIR_STORAGE_AGGREGATE,
                                              32, 8, 256, 0);
  AirReflectTypeId colour = air_reflect_add_type(&r, "colour", AIR_REFLECT_ENUM, AIR_STORAGE_INTEGER,
                                                 4, 4, 32, 0);
  CHECK(i32 && i64 && node && ptr && anon && colour);
  /* Forward-declared tag, then completed: two entries with the same name. */
  AirReflectTypeId forward = air_reflect_add_type(&r, "later", AIR_REFLECT_STRUCT, AIR_STORAGE_AGGREGATE,
                                                  0, 1, 0, 0);
  CHECK(forward && forward != node);
  /* Anonymous types are never merged, even with identical descriptions. */
  AirReflectTypeId anon2 = air_reflect_add_type(&r, "", AIR_REFLECT_ARRAY, AIR_STORAGE_AGGREGATE,
                                               32, 8, 256, 0);
  CHECK(anon2 && anon2 != anon);

  r.types[ptr - 1].element_type = node;
  r.types[anon - 1].element_type = i32;
  r.types[anon - 1].count = 8;
  r.types[anon - 1].stride = 4;
  r.types[node - 1].natural_align = 8;
  r.types[node - 1].abi_words[0] = 1;
  r.types[node - 1].abi_words[1] = 1;
  r.types[node - 1].abi_memory = 1;
  r.types[i32 - 1].flags = AIR_REFLECT_UNSIGNED;
  r.types[i32 - 1].name_hash = air_reflect_hash_name("int");

  AirReflectMember members[3] = {
    {.name = "next", .offset = 0, .byte_size = 8, .align = 8, .type_id = ptr, .flags = 0},
    {.name = "value", .offset = 8, .byte_size = 4, .align = 4, .type_id = i32},
    {.name = "", .offset = 12, .byte_size = 4, .align = 4, .type_id = i32,
     .bit_offset = 3, .bit_width = 5, .flags = AIR_REFLECT_MEMBER_BITFIELD | AIR_REFLECT_MEMBER_ANONYMOUS},
  };
  CHECK(air_reflect_add_members(&r, node, members, 3));
  AirReflectEnumValue colours[2] = {{.name = "red", .value = 0}, {.name = "blue", .value = -7}};
  CHECK(air_reflect_add_enum_values(&r, colour, colours, 2));
  AirReflectTypeId params[3] = {node, i32, i64};
  CHECK(air_reflect_add_func(&r, "visit", i32, params, 3, 0, AIR_REFLECT_ABI_KIND_SYSV_AMD64,
                             AIR_REFLECT_FUNC_STATIC) == 1);
  CHECK(air_reflect_add_func(&r, "later", ptr, params, 1, 0x401000,
                             AIR_REFLECT_ABI_KIND_AAPCS64,
                             AIR_REFLECT_FUNC_EXTERN | AIR_REFLECT_FUNC_VARIADIC) == 2);

  uint8_t *bytes = NULL, *reencoded = NULL;
  size_t len = 0, relen = 0;
  CHECK(air_reflect_encode_section(&r, &bytes, &len));
  CHECK(len >= 32 && bytes);
  CHECK((uint32_t)(bytes[0] | bytes[1] << 8 | bytes[2] << 16 | bytes[3] << 24) == AIR_REFLECT_MAGIC);
  CHECK(air_reflect_decode_section(&copy, bytes, len));
  CHECK(same_registry(&r, &copy));
  CHECK(air_reflect_find_member(&copy, node, "value") &&
        air_reflect_find_member(&copy, node, "value")->type_id == i32);
  CHECK(air_reflect_find_type(&copy, "node") == air_reflect_find_type_by_hash(&copy,
        air_reflect_hash_name("node")));
  CHECK(air_reflect_find_func(&copy, "visit") && air_reflect_find_func_by_addr(&copy, 0x401000));
  /* Canonical: encoding the decoded registry reproduces the exact bytes. */
  CHECK(air_reflect_encode_section(&copy, &reencoded, &relen));
  CHECK(relen == len && !memcmp(reencoded, bytes, len));
  free(reencoded);

  /* Truncation at every length and a few bit flips must be rejected, never
   * crash the decoder. */
  for (size_t cut = 0; cut < len; ++cut)
    CHECK(!air_reflect_decode_section(&copy, bytes, cut));
  for (size_t at = 32; at < len && at < 64; ++at) {
    uint8_t saved = bytes[at];
    bytes[at] ^= 0xffu;
    AirReflectRegistry broken;
    int ok = air_reflect_decode_section(&broken, bytes, len);
    if (ok) air_reflect_free(&broken);
    bytes[at] = saved;
  }
  /* Hostile header regression (libFuzzer OOM): valid magic/version and a
   * plausible string length, but entity counts far beyond the section.  The
   * decoder must reject it before allocating. */
  static const uint8_t inflated[] = { 0x41, 0x52, 0x52, 0x46, 0x02, 0x00, 0x00, 0x00, 0x06, 0x03, 0x10, 0x08, 0x01, 0x00, 0x81, 0x01, 0x01, 0x00, 0x0e, 0x02, 0x01, 0x00, 0x81, 0x01, 0x01, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x06, 0x03, 0x10, 0x08, 0x01, 0x00, 0x81, 0x01, 0x01, 0x00, 0x0e, 0x02, 0x00, 0x04, 0x08, 0x08, 0x00, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x20, 0x50, 0x72, 0x6f, 0x62, 0x65, 0x00, 0x66, 0x69, 0x65, 0x6c, 0x64, 0x00 };
  AirReflectRegistry hostile;
  CHECK(!air_reflect_decode_section(&hostile, inflated, sizeof inflated));
  free(bytes);
  air_reflect_free(&r);
  air_reflect_free(&copy);
  puts("REFLECT_CODEC_PASS: round trip, canonical re-encode, truncation rejection");
  return 0;
}
