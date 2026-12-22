#include "reflect_registry.h"
#include "hc_ir_mirror.h"
#include "aiwn_hash.h"

#include <stdlib.h>

/* Guard the parser-owned graph walk, not just the recursion stack. */
enum { MAX_DEPTH = 64, MAX_TYPES = 4096, MAX_FIELDS = 16384 };
enum { HC_CLASS_EXTERN = 1, HC_MEMBER_STATIC = 64, HC_MEMBER_BITFIELD = 256 };
#define MAX_BYTES (UINT32_MAX / 8u)

typedef struct RefNode {
  const HcCHashClass *cls;
  AirReflectType type;
  enum { PENDING, BUILDING, READY } state;
  struct RefNode *next;
} RefNode;

typedef struct {
  RefNode *nodes;
  size_t types, fields;
  const HcCHashClass *root;
  bool root_is_union;
} Producer;

static const HcCHashClass *complete(const HcCHashClass *c) {
  /* Do not canonicalize a pointer view to a non-pointer forward record. */
  for (unsigned i = 0; c && !c->ptr_stars_cnt && c->fwd_class; ++i) {
    if (i == MAX_DEPTH) return NULL;
    c = c->fwd_class;
  }
  return c;
}

static RefNode *new_node(Producer *p, const HcCHashClass *c) {
  if (p->types == MAX_TYPES) return NULL;
  RefNode *n = calloc(1, sizeof *n);
  if (!n) return NULL;
  ++p->types;
  n->cls = c;
  n->next = p->nodes;
  p->nodes = n;
  n->type.align = n->type.natural_align = 1;
  return n;
}

static RefNode *class_node(Producer *p, const HcCHashClass *c) {
  if (!c) return NULL;
  for (RefNode *n = p->nodes; n; n = n->next)
    if (n->cls == c) return n;
  return new_node(p, c);
}

static AirReflectType *describe(Producer *p, const HcCHashClass *c,
                                unsigned depth);

static AirReflectType *array(Producer *p, const HcCArrayDim *d,
                              AirReflectType *element, unsigned depth) {
  if (!d) return element;
  if (depth >= MAX_DEPTH || d->cnt < 0 || (uint64_t)d->cnt > SIZE_MAX) return NULL;
  element = array(p, d->next, element, depth + 1);
  if (!element || (element->size && (uint64_t)d->cnt > MAX_BYTES / element->size))
    return NULL;
  RefNode *n = new_node(p, NULL);
  if (!n) return NULL;
  AirReflectType *t = &n->type;
  t->kind = AIR_REFLECT_ARRAY;
  t->storage = AIR_STORAGE_AGGREGATE;
  t->align = element->align;
  t->natural_align = element->natural_align;
  t->element = element;
  t->count = (size_t)d->cnt;
  t->stride = element->size;
  t->size = (unsigned)(t->count * t->stride);
  t->bits = t->size * 8;
  return t;
}

static bool members(Producer *p, const HcCHashClass *c, AirReflectField *fields,
                    unsigned cap, unsigned *n, unsigned depth) {
  if (depth >= MAX_DEPTH) return false;
  if (c->base_class &&
      !members(p, c->base_class, fields, cap, n, depth + 1)) return false;
  unsigned seen = 0;
  for (const HcCMemberLst *m = c->member_lst_and_root; m; m = m->next) {
    if (seen++ >= c->member_cnt) return false;
    if (m->flags & HC_MEMBER_STATIC) continue;
    if (m->offset < 0 || *n == cap) return false;
    const HcCHashClass *field_class = m->fun_ptr ? &m->fun_ptr->base : m->member_class;
    AirReflectType *t = describe(p, field_class, depth + 1);
    if (!t) return false;
    t = array(p, m->dim.next, t, depth + 1);
    if (!t || (uint64_t)m->size != t->size) return false;
    AirReflectField f = {.name = (const char *)m->str, .type = *t,
                         .offset = (uint64_t)m->offset};
    if (m->flags & HC_MEMBER_BITFIELD) {
      const uint64_t bits = (uint64_t)m->dft_val;
      f.flags = AIR_REFLECT_FIELD_BITFIELD;
      f.bit_width = (unsigned)(bits & 255);
      f.bit_offset = (unsigned)(bits >> 8);
      if (!f.bit_width || (bits >> 8) > UINT32_MAX) return false;
    }
    fields[(*n)++] = f;
  }
  return true;
}

static AirReflectType *describe(Producer *p, const HcCHashClass *c,
                                unsigned depth) {
  c = complete(c);
  if (!c || depth >= MAX_DEPTH || c->size < 0 || (uint64_t)c->size > MAX_BYTES)
    return NULL;
  RefNode *n = class_node(p, c);
  if (!n || n->state == BUILDING) return NULL;
  if (n->state == READY) return &n->type;
  n->state = BUILDING;
  AirReflectType *t = &n->type;
  t->size = (unsigned)c->size;
  t->bits = t->size * 8;
  if (c->ptr_stars_cnt) {
    if (c->ptr_stars_cnt > STAR_CNT - 1 || t->size != 8) return NULL;
    t->kind = AIR_REFLECT_POINTER;
    t->storage = AIR_STORAGE_POINTER;
    t->align = t->natural_align = 8;
    /* Class and function pointer slots have different strides. Preserve the
       function pointer chain, but do not interpret it as a class array. */
    if (c->base.base.type & HC_HTT_FUN) {
      AirReflectType *tail = t;
      for (unsigned i = 1; i < c->ptr_stars_cnt; ++i) {
        RefNode *ptr = new_node(p, NULL);
        if (!ptr) return NULL;
        ptr->type = *t;
        tail->element = &ptr->type;
        tail = &ptr->type;
      }
      RefNode *fn = new_node(p, NULL);
      if (!fn) return NULL;
      fn->type.kind = AIR_REFLECT_FUNCTION;
      fn->type.storage = AIR_STORAGE_POINTER;
      tail->element = &fn->type;
    } else {
      if ((c - 1)->ptr_stars_cnt + 1u != c->ptr_stars_cnt) return NULL;
      /* Reserve the referent ID now, but finish by-value layout before
         following pointer edges. This permits recursive class graphs. */
      RefNode *element = class_node(p, complete(c - 1));
      if (!element) return NULL;
      t->element = &element->type;
    }
  } else if (RT_I8i <= c->raw_type && c->raw_type <= RT_U64i) {
    const unsigned size = 1u << ((unsigned)(c->raw_type - 1) / 2);
    const bool uns = !(c->raw_type & 1);
    if (t->size != size) return NULL;
    t->kind = AIR_REFLECT_INTEGER;
    t->storage = uns ? AIR_STORAGE_UNSIGNED_INTEGER : AIR_STORAGE_SIGNED_INTEGER;
    t->flags = uns ? AIR_REFLECT_UNSIGNED : 0;
    t->align = t->natural_align = size;
  } else if (c->raw_type == RT_I0 || c->raw_type == RT_U0) {
    if (t->size) return NULL;
    t->kind = AIR_REFLECT_VOID;
    t->storage = AIR_STORAGE_VOID;
  } else if (c->raw_type == RT_F32 || c->raw_type == RT_F64 ||
             c->raw_type == RT_P32 || c->raw_type == RT_P64) {
    const bool fp = c->raw_type == RT_F32 || c->raw_type == RT_F64;
    const unsigned size = c->raw_type == RT_F32 || c->raw_type == RT_P32 ? 4 : 8;
    if (t->size != size) return NULL;
    t->kind = fp ? AIR_REFLECT_FLOAT : AIR_REFLECT_INTEGER;
    t->storage = fp ? AIR_STORAGE_FLOAT : AIR_STORAGE_UNSUPPORTED;
    t->align = t->natural_align = size;
  } else if ((c->base.base.type & HC_HTT_FUN) || c->raw_type == RT_FUNC) {
    t->kind = AIR_REFLECT_FUNCTION;
    t->storage = AIR_STORAGE_POINTER;
  } else if (c->raw_type == RT_PTR && (c->base.base.type & HC_HTT_INTERNAL_TYPE)) {
    if (t->size != 8) return NULL;
    t->kind = AIR_REFLECT_POINTER;
    t->storage = AIR_STORAGE_POINTER;
    t->align = t->natural_align = 8;
  } else if (c->raw_type == RT_PTR || c->raw_type == RT_UNDEF) {
    t->kind = c == p->root && p->root_is_union ? AIR_REFLECT_UNION : AIR_REFLECT_STRUCT;
    t->storage = AIR_STORAGE_AGGREGATE;
    if (c->flags & HC_CLASS_EXTERN) {
      if (c->member_cnt || c->member_lst_and_root) return NULL;
      t->flags = AIR_REFLECT_INCOMPLETE;
    } else {
      unsigned cap = 0, levels = 0;
      for (const HcCHashClass *b = c; b; b = b->base_class) {
        if (++levels == MAX_DEPTH || b->member_cnt > MAX_FIELDS - cap) return NULL;
        cap += b->member_cnt;
      }
      if (cap > MAX_FIELDS - p->fields) return NULL;
      p->fields += cap;
      AirReflectField *fields = cap ? calloc(cap, sizeof *fields) : NULL;
      if (cap && !fields) return NULL;
      t->fields = fields;
      if (!members(p, c, fields, cap, &t->nfields, depth)) return NULL;
      bool unaligned = false;
      for (unsigned i = 0; i < t->nfields; ++i) {
        const unsigned a = fields[i].type.natural_align;
        if (a > t->natural_align) t->natural_align = a;
        if (fields[i].offset % a || (fields[i].type.flags & AIR_REFLECT_PACKED))
          unaligned = true;
      }
      if (unaligned || t->size % t->natural_align) t->flags |= AIR_REFLECT_PACKED;
      /* HolyC lays records out byte-aligned even when all offsets happen
         to satisfy their members' natural C alignment. */
      t->align = 1;
    }
  } else {
    return NULL;
  }
  n->state = READY;
  return t;
}

AirReflectTypeId air_holyc_reflect_class(AirReflectRegistry *reg,
    const HcCHashClass *cls, bool root_is_union) {
  Producer p = {.root = complete(cls), .root_is_union = root_is_union};
  AirReflectTypeId id = AIR_REFLECT_TYPE_NONE;
  if (!reg || !p.root || !(p.root->base.base.type & HC_HTT_CLASS)) return id;
  AirReflectType *root = describe(&p, p.root, 0);
  bool valid = root && (!root_is_union || root->kind == AIR_REFLECT_UNION);
  while (valid) {
    RefNode *pending = p.nodes;
    while (pending && (!pending->cls || pending->state == READY))
      pending = pending->next;
    if (!pending) break;
    valid = pending->state == PENDING && describe(&p, pending->cls, 0);
  }
  for (RefNode *n = p.nodes; valid && n; n = n->next)
    valid = air_reflect_type_valid(&n->type);
  if (valid) {
    const uint8_t *name = cls->base.base.str;
    if (!name || !*name) name = p.root->base.base.str;
    id = air_reflect_register_transient_type_desc(reg, (const char *)name, root);
  }
  while (p.nodes) {
    RefNode *n = p.nodes;
    p.nodes = n->next;
    /* Array and pointer nodes borrow element descriptors, not field storage. */
    free((void *)n->type.fields);
    free(n);
  }
  return id;
}
