/* Adapts the C frontend's resolved Type/Field/Var facts to the shared
 * reflection description in air/scalar_storage.h. This file owns no layout
 * rules: it copies what types.c already computed and lets the shared query
 * validate and classify it. */
#include "cir.h"
#if defined(AIR_ENABLE_REFLECTION)
#include "air/reflect.h"
#endif
#include "air/scalar_storage.h"
#include <stdlib.h>

typedef struct ReflectEntry {
  const Type *type;
  AirReflectType value;
#if defined(AIR_ENABLE_REFLECTION)
  AirReflectTypeId reg_id;
#endif
  struct ReflectEntry *next;
} ReflectEntry;

enum { REFLECT_BUCKETS = 256 };
static ReflectEntry *reflect_cache[REFLECT_BUCKETS];
#if defined(AIR_ENABLE_REFLECTION)
static AirReflectRegistry c_reflect_reg;
static bool c_reflect_collect;

void fe_reflect_start(void) {
  air_reflect_init(&c_reflect_reg);
  c_reflect_collect = true;
}

const AirReflectRegistry *fe_reflect_registry(void) {
  return c_reflect_collect ? &c_reflect_reg : NULL;
}

int fe_reflect_encode_section(uint8_t **out_buf, size_t *out_len) {
  return air_reflect_encode_section(fe_reflect_registry(), out_buf, out_len);
}

static _Noreturn void reflect_failed(void) {
  fe_error((SrcLoc){0}, "cannot collect AIR reflection metadata");
}
#endif

static unsigned reflect_hash(const Type *t) {
  uintptr_t p=(uintptr_t)t;
  return (unsigned)((p>>4)^(p>>12))&(REFLECT_BUCKETS-1);
}

/* The ABI walk in the shared query uses this instead of re-deriving a
 * language's natural alignment from size and kind. Keep the exact
 * psABI rule the CIR classifier has always applied. */
static unsigned c_natural_align(const Type *t) {
  unsigned natural=t->align;
  if(t->kind==TY_INT&&t->size>natural)
    natural=t->size>8&&!t->rank?8:t->size;
  else if((t->kind==TY_FLOAT||t->kind==TY_PTR||t->kind==TY_VECTOR)&&t->size>natural)
    natural=t->size;
  return natural;
}

static AirStorageKind c_storage(const Type *t) {
  AirIntegerStorage s;
  switch(t->kind) {
  case TY_VOID: return AIR_STORAGE_VOID;
  case TY_FLOAT: return AIR_STORAGE_FLOAT;
  case TY_PTR: case TY_NULLPTR: case TY_FN: return AIR_STORAGE_POINTER;
  case TY_STRUCT: case TY_UNION: case TY_ARRAY: case TY_COMPLEX: case TY_VECTOR:
    return AIR_STORAGE_AGGREGATE;
  case TY_INT: case TY_ENUM: case TY_BOOL:
    if(air_query_integer_storage(t->uns?AIR_STORAGE_UNSIGNED_INTEGER:AIR_STORAGE_SIGNED_INTEGER,
                                 t->bits,t->size,t->align,&s)) return s.kind;
    return AIR_STORAGE_INTEGER;
  case TY_POSIT:
    /* Posit representation belongs to its own lane; keep the generic
       scalar layout without claiming a fixed-width integer recipe. */
    return AIR_STORAGE_UNSUPPORTED;
  }
  return AIR_STORAGE_UNSUPPORTED;
}

static AirReflectKind c_kind(const Type *t) {
  switch(t->kind) {
  case TY_VOID: return AIR_REFLECT_VOID;
  case TY_BOOL: return AIR_REFLECT_BOOL;
  case TY_INT: case TY_POSIT: return AIR_REFLECT_INTEGER;
  case TY_FLOAT: return AIR_REFLECT_FLOAT;
  case TY_PTR: case TY_NULLPTR: return AIR_REFLECT_POINTER;
  case TY_ARRAY: return AIR_REFLECT_ARRAY;
  case TY_STRUCT: return AIR_REFLECT_STRUCT;
  case TY_UNION: return AIR_REFLECT_UNION;
  case TY_ENUM: return AIR_REFLECT_ENUM;
  case TY_COMPLEX: return AIR_REFLECT_COMPLEX;
  case TY_VECTOR: return AIR_REFLECT_VECTOR;
  case TY_FN: return AIR_REFLECT_FUNCTION;
  }
  return AIR_REFLECT_VOID;
}

static AirReflectType *c_reflect(const Type *t);

static AirReflectType *reflect_entry(const Type *t,bool cache) {
  ReflectEntry *e=fe_alloc(sizeof *e);
  *e=(ReflectEntry){.type=t};
  if(cache) {
    unsigned h=reflect_hash(t);
    e->next=reflect_cache[h];
    reflect_cache[h]=e;
  }
  AirReflectType *r=&e->value;
  r->kind=c_kind(t);
  r->storage=c_storage(t);
  r->size=t->size;
  r->align=t->align?t->align:1;
  r->bits=t->bits;
  r->natural_align=c_natural_align(t);
  r->flags=t->uns?AIR_REFLECT_UNSIGNED:0;
  switch(t->kind) {
  case TY_PTR: case TY_FN:
    /* Layout validation and ABI classification never follow pointees or
       function results. They are only part of the optional type graph. */
#if defined(AIR_ENABLE_REFLECTION)
    if(c_reflect_collect) r->element=c_reflect(t->base);
#endif
    break;
  case TY_ARRAY:
    r->element=c_reflect(t->base);
    r->count=t->count;
    r->stride=t->base?t->base->size:0;
    if(t->incomplete||fe_type_vla_count(t)||t->vla_star)r->flags|=AIR_REFLECT_INCOMPLETE|AIR_REFLECT_FLEXIBLE;
    break;
  case TY_COMPLEX:
    r->element=c_reflect(t->base);
    break;
  case TY_STRUCT: case TY_UNION:
    if(t->incomplete)r->flags|=AIR_REFLECT_INCOMPLETE;
    if(fe_tag_attrs(t)&&fe_tag_attrs(t)->packed)r->flags|=AIR_REFLECT_PACKED;
    if(!t->incomplete) {
      unsigned n=0;
      for(const Field *f=t->fields;f;f=f->next)++n;
      AirReflectField *fields=n?fe_alloc(n*sizeof *fields):NULL;
      unsigned i=0;
      for(const Field *f=t->fields;f;f=f->next,++i) {
        fields[i].name=f->name;
        fields[i].type=*c_reflect(f->type);
        fields[i].offset=f->offset;
        fields[i].bit_offset=f->bit_offset;
        fields[i].bit_width=f->bit_width;
        /* Unnamed scalar members are always bit-fields (possibly zero
           width); anonymous struct/union members are real subobjects. */
        if(f->bit_width||(!f->name&&f->type->kind!=TY_STRUCT&&f->type->kind!=TY_UNION))
          fields[i].flags=AIR_REFLECT_FIELD_BITFIELD;
      }
      r->fields=fields;
      r->nfields=n;
    }
    break;
  default:
    break;
  }
  return r;
}

static AirReflectType *c_reflect(const Type *t) {
  if(!t) return NULL;
  /* A tag is filled in after its forward declaration, so only completed
     types have an immutable description worth caching. */
  if(t->incomplete) return reflect_entry(t,false);
  unsigned h=reflect_hash(t);
  for(ReflectEntry *e=reflect_cache[h];e;e=e->next)
    if(e->type==t) return &e->value;
  return reflect_entry(t,true);
}

#if defined(AIR_ENABLE_REFLECTION)
static ReflectEntry *cached_entry(const Type *t) {
  if (!t || t->incomplete) return NULL;
  for (ReflectEntry *e=reflect_cache[reflect_hash(t)]; e; e=e->next)
    if (e->type==t) return e;
  return NULL;
}

static AirReflectTypeId ensure_reg_type_id(const Type *t, const char *name_opt) {
  if (!t) return AIR_REFLECT_TYPE_NONE;
  AirReflectType *r=c_reflect(t);
  ReflectEntry *e=cached_entry(t);
  if (e && e->reg_id) return e->reg_id;
  AirReflectRegistry *reg=&c_reflect_reg;
  const char *name=(name_opt && *name_opt) ? name_opt : fe_type_tag_name(t);
  /* Distinct parameter pointer types often share one completed record.
   * Reuse its exact frontend ID, not a tag spelling or layout; a pointer
   * captured before the record was completed must keep its old description.
   * A pointer's own ABI classification does not inspect the pointee. */
  AirReflectTypeId id;
  ReflectEntry *pointee = (r->kind==AIR_REFLECT_POINTER && t->base &&
                          (t->base->kind==TY_STRUCT || t->base->kind==TY_UNION))
                            ? cached_entry(t->base) : NULL;
  if (pointee && pointee->reg_id && r->element==&pointee->value) {
    AirReflectType pointer=*r;
    pointer.element=NULL;
    id=air_reflect_register_type_desc(reg,name,&pointer);
    if (id) reg->types[id-1].element_type=pointee->reg_id;
  } else {
    id=air_reflect_register_type_desc(reg,name,r);
  }
  if (!id) reflect_failed();
  if (e) e->reg_id=id;
  return id;
}
#endif

void fe_reflect_record(const Type *t,SrcLoc loc) {
  /* A diagnosed declaration may have recovered to an arbitrary layout.
     Never add a second internal diagnostic on top of the source one. */
  if(fe_semantic_failed()) return;
  AirReflectType *r=c_reflect(t);
  if(!air_reflect_type_valid(r)) {
    fe_error(loc,"record '%s' has inconsistent shared layout metadata",
             fe_type_tag_name(t)?fe_type_tag_name(t):"<anonymous>");
    return;
  }
  /* Publish complete struct/union/enum layouts into the shared AirReflectRegistry
   * so C23 consumers and airdb can query member offsets, bit-fields, and psABI
   * classification through the same ID-indexed format as HolyC. */
#if defined(AIR_ENABLE_REFLECTION)
  if(c_reflect_collect && !t->incomplete)
    (void)ensure_reg_type_id(t, fe_type_tag_name(t));
#endif
}

int fe_reflect_abi(const Type *t,unsigned lanes[2]) {
  AirReflectAbi abi;
  int ok=air_reflect_abi_words(c_reflect(t),&abi);
  lanes[0]=abi.word[0];
  lanes[1]=abi.word[1];
  return ok;
}

int fe_reflect_abi_memory(const Type *t) {
  return air_reflect_abi_memory(c_reflect(t));
}

void fe_reflect_declaration(const Var *v) {
  if(!v||!v->name||!*v->name||!v->type) return;
  AirReflectDecl d={
    .name=v->name,
    .kind=v->kind==V_FUNCTION?AIR_DECL_FUNCTION:
          v->kind==V_TYPEDEF?AIR_DECL_TYPEDEF:
          v->kind==V_ENUM?AIR_DECL_ENUM_CONSTANT:
          v->kind==V_OBJECT?AIR_DECL_OBJECT:AIR_DECL_TAG,
    .type=*c_reflect(v->type),
    .location=AIR_LOCATION_NONE,
  };
  if(!air_reflect_decl_valid(&d)) {
    fe_error(v->loc,"declaration '%s' has inconsistent shared reflection metadata",v->name);
    return;
  }
#if defined(AIR_ENABLE_REFLECTION)
  if(!c_reflect_collect) return;
  AirReflectRegistry *reg = &c_reflect_reg;
  if(v->kind==V_TYPEDEF) {
    (void)ensure_reg_type_id(v->type, v->name);
  } else if(v->kind==V_ENUM) {
    AirReflectTypeId enum_id = ensure_reg_type_id(v->type, fe_type_tag_name(v->type));
    if(enum_id) {
      AirReflectEnumValue ev = {.name=v->name, .value=(int64_t)v->enum_value};
      if (!air_reflect_add_enum_values(reg, enum_id, &ev, 1)) reflect_failed();
    }
  } else if(v->kind==V_FUNCTION && v->type->kind==TY_FN) {
    AirReflectTypeId ret_id = ensure_reg_type_id(v->type->base, NULL);
    uint32_t np = 0;
    for(const Var *p = v->type->params; p; p = p->next) ++np;
    AirReflectTypeId *params = np ? calloc(np, sizeof *params) : NULL;
    if(np && !params) reflect_failed();
    if(params) {
      uint32_t i = 0;
      for(const Var *p = v->type->params; p; p = p->next, ++i)
        params[i] = p->type ? ensure_reg_type_id(p->type, NULL) : AIR_REFLECT_TYPE_NONE;
    }
    uint32_t abi_kind = v->type->ms_abi ? AIR_REFLECT_ABI_KIND_WIN64 : AIR_REFLECT_ABI_KIND_SYSV_AMD64;
    uint32_t fflags = 0;
    if(v->type->vararg) fflags |= AIR_REFLECT_FUNC_VARIADIC;
    if(v->internal) fflags |= AIR_REFLECT_FUNC_STATIC;
    if(v->external) fflags |= AIR_REFLECT_FUNC_EXTERN;
    if(v->inline_hint) fflags |= AIR_REFLECT_FUNC_INLINE;
    if (!air_reflect_add_func(reg, v->name, ret_id, params, np, 0, abi_kind, fflags))
      reflect_failed();
    free(params);
  }
#endif
}
