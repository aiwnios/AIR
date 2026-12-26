/* Shared AIR recipes for already resolved scalar storage facts.
 * Frontends own language types and layout. This header neither interprets
 * source declarations nor derives an address, object layout or ABI. */
#pragma once
#include "air/ir.h"

typedef enum {
  AIR_STORAGE_UNSUPPORTED,
  AIR_STORAGE_SIGNED_INTEGER,
  AIR_STORAGE_UNSIGNED_INTEGER,
  /* Reflection-only storage facts. air_query_integer_storage never accepts
   * these kinds, so the fixed-width load/store recipe is unchanged. */
  AIR_STORAGE_INTEGER,
  AIR_STORAGE_FLOAT,
  AIR_STORAGE_POINTER,
  AIR_STORAGE_AGGREGATE,
  AIR_STORAGE_VOID,
} AirStorageKind;

typedef struct {
  AirStorageKind kind;
  unsigned bytes;
  unsigned alignment; /* declared when supplied; zero means unavailable */
} AirIntegerStorage;

/* Support only full-byte, fixed-width integer storage. Alignment is
 * metadata, not a proof about a particular address, and is never inferred
 * from the object size. Rejection leaves the result untouched. */
static inline int air_query_integer_storage(AirStorageKind kind,unsigned bits,
                                            unsigned bytes,unsigned alignment,
                                            AirIntegerStorage *out) {
  if (!out || (kind!=AIR_STORAGE_SIGNED_INTEGER && kind!=AIR_STORAGE_UNSIGNED_INTEGER) ||
      (bytes!=1 && bytes!=2 && bytes!=4 && bytes!=8) || bits!=8*bytes ||
      (alignment && (alignment&(alignment-1))))
    return 0;
  *out=(AirIntegerStorage){kind,bytes,alignment};
  return 1;
}

/* AIR_LOAD's low bits are the physical byte width; bit 4 requests signed
 * extension. An integer AIR_STORE never requests extension. No address or
 * alignment effect is added to either operation. Use only a queried record. */
static inline unsigned air_integer_storage_load_aux(AirIntegerStorage s) {
  return s.bytes|(s.kind==AIR_STORAGE_SIGNED_INTEGER?16u:0u);
}
static inline unsigned air_integer_storage_store_aux(AirIntegerStorage s) {
  return s.bytes;
}

/* Normalize the low 1, 2 or 4 bytes in a word carrier. Signedness is a
 * source storage fact, independent of the destination AIR word tag (HolyC
 * also uses I64 to carry unsigned bits). The caller has already checked
 * the width/type, evaluated the operand, and owns emission/debug metadata. */
static inline AirValue air_integer_extend_bytes(unsigned source,unsigned bytes,
                                               int is_signed,AirType carrier) {
  return (AirValue){.op=is_signed?AIR_SEXT:AIR_ZEXT,.type=carrier,.a=source,.aux=(int)bytes};
}

typedef unsigned (*AirScalarEmit)(void *, AirValue);

/* Test an already materialized word against typed +0. IEEE F32/F64 use
 * floating NE (true on unordered, false for either signed zero). Integer
 * words use integer NE regardless of signedness. The caller has chosen the
 * zero/result tags and still owns coercions, branch shape and ABI rules. */
static inline unsigned air_lower_scalar_truth(void *ctx,AirScalarEmit emit,AirType zero_type,
                                             AirType result_type,unsigned value) {
  unsigned zero=emit(ctx,(AirValue){.op=AIR_IMM,.type=zero_type});
  AirOp cmp=(zero_type==AIR_F32||zero_type==AIR_F64)?AIR_FCMP:AIR_ICMP;
  return emit(ctx,(AirValue){.op=cmp,.type=result_type,.a=value,.b=zero,.aux=AIR_CC_NE});
}

/* ------------------------------------------------------------------------
 * Shared reflection and layout facts.
 *
 * A producer owns its source types and has already laid every object out.
 * The records below are the single typed description of those resolved facts
 * consumed by both frontends and the debug/airdb metadata paths. Nothing here
 * parses a declaration, selects a language layout rule or exposes a raw AST.
 * Descriptions are caller-owned; pointer members are borrowed and must stay
 * alive while the description is queried.
 *
 * A type is a shallow tree: records and arrays own their members by value,
 * while pointer/function targets are descriptive links and are deliberately
 * not followed by validation (they may be self-referential).
 * ------------------------------------------------------------------------ */

typedef enum {
  AIR_REFLECT_VOID,
  AIR_REFLECT_BOOL,
  AIR_REFLECT_INTEGER,
  AIR_REFLECT_FLOAT,
  AIR_REFLECT_POINTER,
  AIR_REFLECT_ARRAY,
  AIR_REFLECT_STRUCT,
  AIR_REFLECT_UNION,
  AIR_REFLECT_ENUM,
  AIR_REFLECT_COMPLEX,
  AIR_REFLECT_VECTOR,
  AIR_REFLECT_FUNCTION,
} AirReflectKind;

enum {
  AIR_REFLECT_INCOMPLETE = 1u, /* no members or element count yet */
  AIR_REFLECT_FLEXIBLE   = 2u, /* last array member has no bound */
  AIR_REFLECT_PACKED     = 4u, /* members admit reduced alignment */
  AIR_REFLECT_UNSIGNED   = 8u, /* integer/enum/bit-field signedness */
};

typedef struct AirReflectType AirReflectType;
typedef struct AirReflectField AirReflectField;

struct AirReflectType {
  AirReflectKind kind;
  AirStorageKind storage; /* scalar storage fact, else AIR_STORAGE_UNSUPPORTED */
  unsigned size, align, bits;
  unsigned natural_align; /* 0 means align; ABI misalignment uses this */
  unsigned flags;
  const AirReflectType *element; /* pointer/array element, complex part, result */
  size_t count;                  /* array elements */
  unsigned stride;               /* array byte stride */
  const AirReflectField *fields;
  unsigned nfields;
};

enum {
  /* A zero-width bit-field has bit_width zero like an ordinary member, so
     the producer marks it explicitly. Nonzero widths are self-describing. */
  AIR_REFLECT_FIELD_BITFIELD = 1u,
};

struct AirReflectField {
  const char *name; /* NULL for an anonymous member */
  AirReflectType type;
  uint64_t offset;     /* byte offset of the storage unit */
  unsigned bit_offset; /* within the storage unit; zero for ordinary members */
  unsigned bit_width;  /* zero for ordinary members and zero-width bit-fields */
  unsigned flags;
};

typedef enum {
  AIR_DECL_OBJECT,
  AIR_DECL_PARAMETER,
  AIR_DECL_FUNCTION,
  AIR_DECL_TYPEDEF,
  AIR_DECL_FIELD,
  AIR_DECL_ENUM_CONSTANT,
  AIR_DECL_TAG,
} AirDeclKind;

typedef enum { AIR_LOCATION_NONE, AIR_LOCATION_REGISTER, AIR_LOCATION_FRAME } AirLocationKind;

/* One named declaration. location_value is the producer's register number
 * (AIR_LOCATION_REGISTER) or frame displacement in bytes
 * (AIR_LOCATION_FRAME); it is zero when the location is unavailable. */
typedef struct {
  const char *name;
  const char *type_name; /* optional spelling used by legacy debug records */
  AirDeclKind kind;
  AirReflectType type;
  AirLocationKind location;
  int32_t location_value;
  unsigned pointer_stars;  /* 0 derives the depth from type */
  uint64_t total_elements; /* 0 derives the flattened array count */
  uint32_t flags;
} AirReflectDecl;

/* The subset of declaration facts carried by a legacy HCRT debug local and
 * consumed by airdb. pointer_stars and total_elements are already saturated
 * to the legacy 32-bit fields. */
typedef struct {
  const char *name, *type_name;
  int32_t legacy_register, legacy_offset;
  uint32_t pointer_stars, total_elements;
} AirReflectDebugLocal;

/* SysV AMD64 eightbyte classes. The numbering is the one CIR already uses.
 * NONE is padding, and COMPLEX_X87 is a whole-object result marker. */
typedef enum {
  AIR_REFLECT_ABI_NONE,
  AIR_REFLECT_ABI_INTEGER,
  AIR_REFLECT_ABI_SSE,
  AIR_REFLECT_ABI_X87,
  AIR_REFLECT_ABI_X87UP,
  AIR_REFLECT_ABI_SSEUP,
  AIR_REFLECT_ABI_COMPLEX_X87,
} AirReflectAbiClass;

typedef struct { unsigned char word[2]; } AirReflectAbi;

static inline int air_reflect_pow2(unsigned n) { return n && !(n & (n - 1)); }

static inline int air_reflect_name_eq(const char *a,const char *b) {
  if (!a || !b) return a == b;
  while (*a && *a == *b) { ++a; ++b; }
  return *a == *b;
}

static inline unsigned air_reflect_natural_align(const AirReflectType *t) {
  return t ? (t->natural_align ? t->natural_align : t->align) : 0;
}

/* Follow the descriptive pointer chain. More than 255 levels is rejected so
 * the result fits every legacy debug field. */
static inline int air_reflect_pointer_stars(const AirReflectType *t) {
  unsigned n = 0;
  while (t && t->kind == AIR_REFLECT_POINTER) {
    if (++n > 255) return 0;
    t = t->element;
  }
  return (int)n;
}

/* Flatten all array dimensions. Zero is also the failure value for an
 * incomplete/flexible dimension or an overflowing product. */
static inline uint64_t air_reflect_total_elements(const AirReflectType *t) {
  uint64_t n = 1;
  while (t && t->kind == AIR_REFLECT_ARRAY) {
    if (!t->count || n > UINT64_MAX / t->count) return 0;
    n *= t->count;
    t = t->element;
  }
  return n;
}

static inline const AirReflectField *air_reflect_field(const AirReflectType *t,
                                                       const char *name) {
  if (!t || !name || (t->kind != AIR_REFLECT_STRUCT && t->kind != AIR_REFLECT_UNION))
    return NULL;
  for (unsigned i = 0; i < t->nfields; ++i)
    if (t->fields[i].name && air_reflect_name_eq(t->fields[i].name, name))
      return &t->fields[i];
  return NULL;
}

/* Copy a named member's resolved layout. Rejection leaves out untouched. */
static inline int air_reflect_member(const AirReflectType *t,const char *name,
                                     AirReflectField *out) {
  const AirReflectField *f = air_reflect_field(t, name);
  if (!f || !out) return 0;
  *out = *f;
  return 1;
}

/* Shallow structural validation: every fact needed by a consumer must be
 * self-consistent, but this is metadata checking, not a proof about an
 * address or a source program. */
static inline int air_reflect_type_valid(const AirReflectType *t) {
  if (!t || t->kind > AIR_REFLECT_FUNCTION || !air_reflect_pow2(t->align) ||
      t->size > 0xffffffffu / 8 || t->bits > 8 * t->size ||
      (t->nfields && !t->fields))
    return 0;
  switch (t->kind) {
  case AIR_REFLECT_ARRAY:
    if (!t->element || !air_reflect_type_valid(t->element)) return 0;
    if (t->flags & (AIR_REFLECT_INCOMPLETE | AIR_REFLECT_FLEXIBLE)) return t->size == 0;
    /* A zero-length array is a GNU extension with no storage, not an
       incomplete flexible member. */
    if (!t->count) return t->size == 0;
    if (t->stride < t->element->size ||
        (t->stride && t->count > SIZE_MAX / t->stride) ||
        t->count * t->stride != t->size)
      return 0;
    return 1;
  case AIR_REFLECT_STRUCT:
  case AIR_REFLECT_UNION: {
    if (t->flags & AIR_REFLECT_INCOMPLETE) return !t->nfields;
    for (unsigned i = 0; i < t->nfields; ++i) {
      const AirReflectField *f = &t->fields[i];
      if (!air_reflect_type_valid(&f->type) || f->offset > t->size ||
          f->offset > UINT64_MAX / 8)
        return 0;
      uint64_t end = f->offset * 8;
      const int bitfield = f->bit_width || (f->flags & AIR_REFLECT_FIELD_BITFIELD);
      if (bitfield) {
        /* bit_offset is relative to the allocation unit (the declared
           storage size), not to the value's semantic bit width: a
           _BitInt(22) field may start at bit 22 of its 32-bit unit. A
           zero-width bit-field reserves no bits. */
        if (f->bit_width) {
          /* A packed bit-field may span allocation units: bit_offset is
             then an offset inside a byte and the field continues in the
             following unit(s). The record-size check below is the real
             containment proof. */
          uint64_t unit = (uint64_t)f->type.size * 8;
          if (!unit) return 0;
          end += f->bit_offset + f->bit_width;
        }
      } else {
        if (f->bit_offset) return 0;
        end += (uint64_t)f->type.size * 8;
      }
      if (end > (uint64_t)t->size * 8) return 0;
    }
    /* Declaration alignment may exceed a record's own natural alignment
       (for example `_Alignas(16) struct Packet data;`), so size need not be
       a multiple of the alignment carried by an object type. */
    return 1;
  }
  case AIR_REFLECT_POINTER:
  case AIR_REFLECT_FUNCTION:
    return 1; /* element is descriptive and may be self-referential */
  default:
    return 1;
  }
}

/* SysV AMD64 aggregate classification, mirroring the psABI walk already used
 * by the C frontend: bit-fields occupy INTEGER eightbytes, arrays recurse per
 * element, unions merge every alternative at offset zero, and an x87 member
 * may only occupy the first eightbyte. Returns 1 when a register class was
 * produced. On rejection word[] still carries the partial classes, exactly
 * like the in-place CIR walk; callers decide whether the object is memory. */
static inline int air_reflect_abi_merge(unsigned *lane,unsigned add) {
  if (!*lane || *lane == add) { *lane = add; return 1; }
  if (*lane == 1 /* INTEGER */ || add == 1) { *lane = 1; return 1; }
  if ((*lane == 2 && add == 5) || (*lane == 5 && add == 2)) { *lane = 2; return 1; }
  return 0; /* x87 conflicting with SSE or with the other x87 lane */
}

static inline int air_reflect_abi_walk(const AirReflectType *t,unsigned offset,
                                       unsigned *lanes) {
  if (!t) return 0;
  switch (t->kind) {
  case AIR_REFLECT_STRUCT:
  case AIR_REFLECT_UNION:
    if (t->flags & AIR_REFLECT_INCOMPLETE) return 1;
    for (unsigned i = 0; i < t->nfields; ++i) {
      const AirReflectField *f = &t->fields[i];
      if (f->bit_width) {
        uint64_t bit = (uint64_t)(offset + f->offset) * 8 + f->bit_offset;
        for (uint64_t j = bit / 64; j <= (bit + f->bit_width - 1) / 64; ++j)
          if (j < 2) lanes[j] = 1;
      } else if ((f->name || f->type.kind == AIR_REFLECT_STRUCT ||
                  f->type.kind == AIR_REFLECT_UNION) &&
                 !air_reflect_abi_walk(&f->type, offset + (unsigned)f->offset, lanes))
        return 0;
    }
    return 1;
  case AIR_REFLECT_ARRAY:
    if (!t->element) return 0;
    for (size_t j = 0; j < t->count; ++j)
      if (!air_reflect_abi_walk(t->element, offset + (unsigned)(j * t->element->size), lanes))
        return 0;
    return 1;
  case AIR_REFLECT_VECTOR:
    if(t->size==8 && offset%8==0 && offset/8<2)
      return air_reflect_abi_merge(&lanes[offset/8],AIR_REFLECT_ABI_SSE);
    return !offset && t->size == 16 && air_reflect_abi_merge(&lanes[0], 2) &&
           air_reflect_abi_merge(&lanes[1], 5);
  default: {
    if (!t->size) return 1;
    unsigned abi = t->kind == AIR_REFLECT_FLOAT ? 2 : 1;
    if (t->kind == AIR_REFLECT_FLOAT && t->bits > 64) {
      if (t->size != 16 || offset) return 0;
      if (t->bits == 128)
        return air_reflect_abi_merge(&lanes[0], 2) && air_reflect_abi_merge(&lanes[1], 5);
      if (t->bits != 80) return 0;
      return air_reflect_abi_merge(&lanes[0], 3) && air_reflect_abi_merge(&lanes[1], 4);
    }
    if (t->kind == AIR_REFLECT_COMPLEX) {
      if (!t->element) return 0;
      return air_reflect_abi_walk(t->element, offset, lanes) &&
             air_reflect_abi_walk(t->element, offset + t->element->size, lanes);
    }
    for (unsigned j = offset / 8; j <= (offset + t->size - 1) / 8; ++j)
      if (j >= 2 || !air_reflect_abi_merge(&lanes[j], abi)) return 0;
    return 1;
  }
  }
}

static inline int air_reflect_abi_words(const AirReflectType *t,AirReflectAbi *out) {
  if (!out) return 0;
  out->word[0] = out->word[1] = 0;
  if (!t) return 0;
  unsigned lanes[2] = {0, 0};
  int ok = air_reflect_abi_walk(t, 0, lanes);
  out->word[0] = (unsigned char)lanes[0];
  out->word[1] = (unsigned char)lanes[1];
  return ok;
}

/* Whether the object itself forces memory: more than two eightbytes or a
 * member whose natural alignment does not divide its offset. */
static inline int air_reflect_misaligned(const AirReflectType *t,size_t offset) {
  if (!t) return 1;
  switch (t->kind) {
  case AIR_REFLECT_ARRAY:
    return air_reflect_misaligned(t->element, offset);
  case AIR_REFLECT_STRUCT:
  case AIR_REFLECT_UNION:
    for (unsigned i = 0; i < t->nfields; ++i) {
      const AirReflectField *f = &t->fields[i];
      if (!f->bit_width && air_reflect_misaligned(&f->type, offset + (size_t)f->offset))
        return 1;
    }
    return 0;
  default: {
    size_t natural = air_reflect_natural_align(t);
    return natural && offset % natural;
  }
  }
}

static inline int air_reflect_abi_memory(const AirReflectType *t) {
  return !t || t->size > 16 || air_reflect_misaligned(t, 0);
}

static inline int air_reflect_decl_valid(const AirReflectDecl *d) {
  if (!d || !d->name || !*d->name || d->kind > AIR_DECL_TAG ||
      d->location > AIR_LOCATION_FRAME || d->pointer_stars > 255 ||
      !air_reflect_type_valid(&d->type))
    return 0;
  return d->location != AIR_LOCATION_NONE || !d->location_value;
}

/* Project a declaration onto the legacy debug-local fields. Explicit
 * pointer_stars/total_elements win; otherwise they come from the type. */
static inline int air_reflect_debug_local(const AirReflectDecl *d,AirReflectDebugLocal *out) {
  if (!out || !air_reflect_decl_valid(d)) return 0;
  unsigned stars = d->pointer_stars ? d->pointer_stars :
                   (unsigned)air_reflect_pointer_stars(&d->type);
  uint64_t elements = d->total_elements ? d->total_elements :
                      air_reflect_total_elements(&d->type);
  if (!elements || elements > UINT32_MAX || stars > 255) return 0;
  AirReflectDebugLocal local = {
    .name = d->name, .type_name = d->type_name,
    .legacy_register = d->location == AIR_LOCATION_REGISTER ? d->location_value : 0,
    .legacy_offset = d->location == AIR_LOCATION_FRAME ? d->location_value : 0,
    .pointer_stars = stars, .total_elements = (uint32_t)elements,
  };
  *out = local;
  return 1;
}
