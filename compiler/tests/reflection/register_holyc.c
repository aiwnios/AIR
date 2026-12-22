#include "reflect_registry.h"
#include "hc_ir_mirror.h"
#include "aiwn_hash.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define NAME(s) ((uint8_t *)(s))
#define CLASS(kind, bytes) { .base.base.type = HC_HTT_CLASS, .raw_type = kind, .size = bytes }

int main(void) {
  /* Class pointers use an adjacent slot, as allocated by PrsClassNew. */
  HcCHashClass node[2] = {CLASS(RT_PTR, 23), CLASS(RT_PTR, 8)};
  HcCHashClass base = CLASS(RT_PTR, 1);
  HcCHashClass u8 = CLASS(RT_U8i, 1);
  HcCHashClass u32 = CLASS(RT_U32i, 4);
  HcCHashClass f32 = CLASS(RT_F32, 4);
  char node_name[] = "Node", tag_name[] = "tag";
  HcCArrayDim inner = {.cnt = 5}, outer = {.cnt = 2, .next = &inner};
  HcCMemberLst tag = {.str = NAME(tag_name), .member_class = &u8, .size = 1};
  HcCMemberLst b = {.str = NAME("hi"), .member_class = &u32, .offset = 19,
                    .size = 4, .flags = 256, .dft_val = (3 << 8) | 5};
  HcCMemberLst a = {.str = NAME("lo"), .member_class = &u32, .offset = 19,
                    .size = 4, .flags = 256, .dft_val = 3, .next = &b};
  HcCMemberLst table = {.str = NAME("table"), .member_class = &u8,
                        .offset = 9, .size = 10, .dim.next = &outer, .next = &a};
  HcCMemberLst next = {.str = NAME("next"), .member_class = node + 1,
                       .offset = 1, .size = 8, .next = &table};
  base.member_cnt = 1;
  base.member_lst_and_root = &tag;
  node[0].base.base.str = NAME(node_name);
  node[0].base_class = &base;
  node[0].member_cnt = 4;
  node[0].member_lst_and_root = &next;
  node[1].ptr_stars_cnt = 1;
  AirReflectRegistry r, decoded;
  air_reflect_init(&r);
  AirReflectTypeId id = air_holyc_reflect_class(&r, node, false);
  CHECK(id);
  const AirReflectTypeEntry *t = air_reflect_find_type(&r, "Node");
  CHECK(t && t->id == id && t->member_count == 5 && t->byte_size == 23);
  CHECK(t->align == 1 && t->natural_align == 8 && (t->flags & AIR_REFLECT_PACKED));
  const AirReflectMember *m = air_reflect_find_member(&r, id, "tag");
  CHECK(m && m->offset == 0 && m->byte_size == 1);
  m = air_reflect_find_member(&r, id, "next");
  CHECK(m && m->offset == 1);
  const AirReflectTypeEntry *ptr = air_reflect_find_type_by_id(&r, m->type_id);
  CHECK(ptr && ptr->kind == AIR_REFLECT_POINTER && ptr->element_type == id);
  m = air_reflect_find_member(&r, id, "table");
  CHECK(m && m->offset == 9 && m->byte_size == 10);
  const AirReflectTypeEntry *arr = air_reflect_find_type_by_id(&r, m->type_id);
  CHECK(arr && arr->kind == AIR_REFLECT_ARRAY && arr->count == 2 && arr->stride == 5);
  arr = air_reflect_find_type_by_id(&r, arr->element_type);
  CHECK(arr && arr->count == 5 && arr->stride == 1);
  m = air_reflect_find_member(&r, id, "hi");
  CHECK(m && m->offset == 19 && m->bit_offset == 3 && m->bit_width == 5);
  CHECK((m->flags & AIR_REFLECT_MEMBER_BITFIELD) && (m->flags & AIR_REFLECT_MEMBER_UNSIGNED));

  HcCHashClass u = CLASS(RT_PTR, 4);
  HcCMemberLst word = {.str = NAME("word"), .member_class = &u32, .size = 4};
  HcCMemberLst real = {.str = NAME("real"), .member_class = &f32, .size = 4, .next = &word};
  u.base.base.str = NAME("Overlay");
  u.member_cnt = 2;
  u.member_lst_and_root = &real;
  AirReflectTypeId uid = air_holyc_reflect_class(&r, &u, true);
  CHECK(uid && uid != id);
  t = air_reflect_find_type_by_id(&r, uid);
  CHECK(t && t->kind == AIR_REFLECT_UNION && t->member_count == 2);
  CHECK(air_reflect_find_member(&r, uid, "real")->offset == 0);
  CHECK(air_reflect_find_member(&r, uid, "word")->offset == 0);

  HcCHashClass opaque = CLASS(RT_PTR, 0), forward = CLASS(RT_PTR, 0);
  opaque.base.base.str = NAME("Opaque");
  opaque.flags = 1;
  AirReflectTypeId opaque_id = air_holyc_reflect_class(&r, &opaque, false);
  CHECK(opaque_id && (air_reflect_find_type_by_id(&r, opaque_id)->flags & AIR_REFLECT_INCOMPLETE));
  forward.base.base.str = NAME("OverlayAlias");
  forward.fwd_class = &u;
  CHECK(air_holyc_reflect_class(&r, &forward, true));
  CHECK(air_reflect_find_type(&r, "OverlayAlias")->byte_size == 4);

  /* A pointer can reach a type that embeds the original root by value. */
  HcCHashClass link = CLASS(RT_PTR, 8);
  HcCHashClass owner[2] = {CLASS(RT_PTR, 8), CLASS(RT_PTR, 8)};
  HcCMemberLst owned = {.str = NAME("owned"), .member_class = &link, .size = 8};
  HcCMemberLst owner_member = {.str = NAME("owner"), .member_class = owner + 1, .size = 8};
  link.base.base.str = NAME("Link");
  link.member_cnt = 1;
  link.member_lst_and_root = &owner_member;
  owner[0].member_cnt = 1;
  owner[0].member_lst_and_root = &owned;
  owner[1].ptr_stars_cnt = 1;
  CHECK(air_holyc_reflect_class(&r, &link, false));

  HcCHashFun fn = {.base = CLASS(RT_PTR, 8)};
  fn.base.base.base.type = HC_HTT_FUN;
  fn.base.ptr_stars_cnt = 1;
  owner_member.flags = HC_MLF_FUN;
  owner_member.fun_ptr = &fn;
  AirReflectTypeId fi = air_holyc_reflect_class(&r, &link, false);
  CHECK(fi);
  m = air_reflect_find_member(&r, fi, "owner");
  CHECK(m);
  ptr = air_reflect_find_type_by_id(&r, m->type_id);
  CHECK(ptr && ptr->kind == AIR_REFLECT_POINTER);
  CHECK(air_reflect_find_type_by_id(&r, ptr->element_type)->kind == AIR_REFLECT_FUNCTION);

  const size_t count = r.type_count;
  b.dft_val = (32 << 8) | 1;
  CHECK(!air_holyc_reflect_class(&r, node, false) && r.type_count == count);
  b.dft_val = 1;
  b.next = &b;
  CHECK(!air_holyc_reflect_class(&r, node, false) && r.type_count == count);
  b.next = NULL;
  node[0].base_class = node;
  CHECK(!air_holyc_reflect_class(&r, node, false) && r.type_count == count);
  node[0].base_class = &base;
  next.member_class = node;
  CHECK(!air_holyc_reflect_class(&r, node, false) && r.type_count == count);
  next.member_class = node + 1;

  /* Registry owns its names and descriptors, including on codec round trip. */
  node_name[0] = tag_name[0] = 'X';
  uint8_t *buf = NULL;
  size_t len = 0;
  CHECK(air_reflect_encode_section(&r, &buf, &len));
  CHECK(air_reflect_decode_section(&decoded, buf, len));
  free(buf);
  air_reflect_free(&r);
  t = air_reflect_find_type(&decoded, "Node");
  CHECK(t && t->id == id && air_reflect_find_member(&decoded, id, "tag"));
  air_reflect_free(&decoded);
  return 0;
}
