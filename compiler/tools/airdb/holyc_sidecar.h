#pragma once
#include "jit_debug_map.h"
#include "air/reflect.h"

/* A sidecar is independent of the current JIT invocation. Bind by the full
 * record shape, not just its name or byte size. The first slice admits only
 * flat records of named nonoverlapping fixed-width integer fields. Member
 * order is immaterial; every sidecar field must match a different live field. */
static inline const AirReflectTypeEntry *airdb_holyc_layout(const AirReflectRegistry *r,
                                                           const AirdbJitLocalMap *v) {
  if (!airdb_jit_local_valid(v)) return NULL;
  const AirReflectTypeEntry *t = air_reflect_find_type(r,v->record);
  if (!t || t->kind != AIR_REFLECT_STRUCT || t->storage != AIR_STORAGE_AGGREGATE ||
      t->flags & (AIR_REFLECT_INCOMPLETE | AIR_REFLECT_FLEXIBLE) ||
      t->byte_size != v->bytes || t->member_count != v->count ||
      t->first_member > r->member_count || v->count > r->member_count-t->first_member) return NULL;
  /* The codec permits separate top-level definitions with one name. There
   * is no module identity in v2, so ambiguity is an unavailable location. */
  for (size_t i=0; i<r->type_count; ++i)
    if (&r->types[i]!=t && r->types[i].name && !strcmp(r->types[i].name,v->record)) return NULL;
  unsigned seen = 0;
  for (unsigned i=0; i<v->count; ++i) {
    const AirReflectMember *m=&r->members[t->first_member+i];
    const AirReflectTypeEntry *s=air_reflect_find_type_by_id(r,m->type_id);
    if (!m->name || !s || s->kind != AIR_REFLECT_INTEGER || m->bit_width || m->bit_offset ||
        (m->flags & ~AIR_REFLECT_MEMBER_UNSIGNED)) return NULL;
    unsigned j;
    for (j=0; j<v->count; ++j) if (!strcmp(v->fields[j].name,m->name)) break;
    if (j==v->count || seen & (1u<<j)) return NULL;
    const AirdbJitField *f=&v->fields[j];
    unsigned w=1u<<((f->raw-1)/2), uns=!(f->raw&1);
    if (m->offset!=f->offset || m->byte_size!=w || s->byte_size!=w ||
        !!(s->flags&AIR_REFLECT_UNSIGNED)!=uns || !!(m->flags&AIR_REFLECT_MEMBER_UNSIGNED)!=uns ||
        s->storage!=(uns ? AIR_STORAGE_UNSIGNED_INTEGER : AIR_STORAGE_SIGNED_INTEGER)) return NULL;
    seen |= 1u<<j;
  }
  return t;
}

static inline bool airdb_holyc_in_scope(const AirdbJitLocalMap *v, uint64_t pc) {
  return pc >= v->base && pc-v->base >= v->lo && pc-v->base < v->hi;
}
