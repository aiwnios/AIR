#include "cir.h"
#include "cir_name_index.h"
#include "air/scalar_storage.h"
#include "air/llvm_emit.h"
#include "air/small_copy.h"
#include "air/simd.h"
#include "air/x64_bmi.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static void *grow(void *old, size_t *cap, size_t count, size_t width) {
  if (count < *cap) return old;
  if (*cap > SIZE_MAX / 2 || !width) fe_error((SrcLoc){0}, "CIR: vector capacity overflow");
  size_t n = *cap ? *cap * 2 : 8;
  if (n > SIZE_MAX / width) fe_error((SrcLoc){0}, "CIR: vector size overflow");
  void *p = realloc(old, n * width);
  if (!p) fe_error((SrcLoc){0}, "CIR: out of memory");
  *cap = n;
  return p;
}

static bool vector_overlay(const Type *t,unsigned off,unsigned width,bool *whole) {
  if (!t->size)return true;
  if (off>width||t->size>width-off)return false;
  if (t->kind==TY_VECTOR) {
    if (off||!(t->size==8||t->size==16||t->size==32||t->size==64))return false;
    if (t->size==width)*whole = true;
    return true;
  }
  if (t->kind==TY_FLOAT)
  return t->bits == 128 ? off == 0 : t->bits <= 64 && off+t->size <= 8;
  if (t->kind==TY_ARRAY) {
    if (!t->base||!t->base->size)return false;
    for (size_t j=0;j<t->count;j++)
    if (!vector_overlay(t->base,off+j*t->base->size,width,whole))return false;
    return true;
  }
  if (t->kind==TY_STRUCT||t->kind==TY_UNION) {
    for (const Field *f=t->fields;f;f=f->next) {
      if (f->bit_width)return false;
      if (f->name||f->type->kind==TY_STRUCT||f->type->kind==TY_UNION)
      if (!vector_overlay(f->type,off+f->offset,width,whole))return false;
    }
    return true;
  }
  if (t->kind==TY_COMPLEX && t->base->size) {
    return vector_overlay(t->base,off,width,whole) && vector_overlay(t->base,off+t->base->size,width,whole);
  }
  return false;
}
CirType cir_type(const Type *t) {
  if (!t) return (CirType){
    .kind = CIR_VOID, .bits = 0, .size = 0, .align = 1, .flags = 0
  };
  unsigned flags = (t->uns || t->kind == TY_POSIT ? CIR_UNSIGNED : 0) |
  (t->is_volatile ? CIR_VOLATILE : 0) |
  (t->is_atomic ? CIR_ATOMIC : 0);
  /* Scalar types never use the aggregate register/memory classifier. Keep
     that work, and its temporary ABI lanes, off the common expression path. */
  switch ((TypeKind)t->kind) {
    case TY_PTR : case TY_NULLPTR : case TY_FN : {
      unsigned width = fe_pointer_width();
      return (CirType){
        .kind = CIR_PTR, .flags = flags, .bits = width, .size = width / 8,
        .align = width / 8
      };
    }
    case TY_BOOL : case TY_INT : case TY_ENUM : case TY_POSIT :
    return (CirType){
      .kind = CIR_INT, .flags = flags | (fe_is_bool(t) ? CIR_BOOL : 0),
      .bits = t->bits, .size = t->size, .align = t->align
    };
    case TY_FLOAT : case TY_VOID :
    return (CirType){
      .kind = t->kind == TY_VOID ? CIR_VOID : CIR_FLOAT,
      .flags = flags | (t->kind == TY_FLOAT
                        && t->float_family == FE_FLOAT_BF16 ? CIR_BFLOAT16 : 0),
      .bits = t->bits, .size = t->size, .align = t->align
    };
    default : break;
  }
  /* The parser has already checked posit semantics and kept the ABI local.
     Only its opaque register/storage representation enters native CIR. */
  unsigned lanes[2] = {0};
  bool abi_ok = fe_reflect_abi(t,lanes);
  bool by_memory = fe_reflect_abi_memory(t) || !abi_ok;
  bool whole = false, wide = (t->size == 32 || t->size == 64) && vector_overlay(t,0,t->size,&whole)
      && whole;
  if (wide)by_memory = false;
  bool sse128 = lanes[0] == AIR_REFLECT_ABI_SSE
      && lanes[1] == AIR_REFLECT_ABI_SSEUP;
  /* A union can merge the low eightbyte with an INTEGER alternative.
     An orphan SSEUP then gets its own SSE slot (psABI post-merge cleanup). */
  if (lanes[1]==AIR_REFLECT_ABI_SSEUP)lanes[1] = AIR_REFLECT_ABI_SSE;
  bool x87 = lanes[0] == AIR_REFLECT_ABI_X87
      && lanes[1] == AIR_REFLECT_ABI_X87UP;
  bool complex_x87 = t->kind == TY_COMPLEX && t->base->bits == 80
      && t->base->size == 16;
  /* Only a top-level complex x87 value gets the two-register result.
     A struct/union containing one is a normal memory-class aggregate. */
  if (!x87&&(lanes[0]>=AIR_REFLECT_ABI_X87||lanes[1]>=AIR_REFLECT_ABI_X87))by_memory =
      true;
  /* A complete X87/X87UP pair is passed on the stack, but returned in ST0.
     CIR_ABI_X87 encodes that whole result, not a packed per-lane class. */
  unsigned abi = wide ? (t->size == 64
                         ? CIR_ABI_ZMM512 : CIR_ABI_AVX256) : complex_x87
      ? CIR_ABI_COMPLEX_X87 : by_memory ? 0 : x87 ? CIR_ABI_X87 : sse128
      ? CIR_ABI_SSE128 : lanes[0] | (lanes[1] << 2);
  return (CirType){
    .kind = CIR_AGG, .flags = flags | (by_memory || x87 ? CIR_BY_MEMORY : 0),
    .abi = (uint8_t)abi, .bits = t->bits, .size = t->size, .align = t->align
  };
}
CirFn *cir_function(CirModule *m, const char *name, CirType result,
                    const CirType *params, size_t nparams, bool internal, bool variadic) {
  CirFn *f = fe_alloc(sizeof *f);
  *f = (CirFn){
    .name = name, .result = result, .nparams = nparams,
    .internal = internal, .variadic = variadic, .next_id = 1
  };
  if (nparams > SIZE_MAX / sizeof *params) fe_error((SrcLoc){0},"CIR: too many parameters");
  if (nparams) {
    f->params = fe_alloc(nparams * sizeof *params);
    memcpy(f->params,params,nparams * sizeof *params);
  }
  m->fns = grow(m->fns,&m->cap,m->len,sizeof *m->fns);
  m->fns[m->len++] = f;
  return f;
}
CirId cir_block(CirFn *f) {
  if (f->len >= UINT_MAX) fe_error((SrcLoc){0}, "CIR: too many blocks");
  f->blocks = grow(f->blocks,&f->cap,f->len,sizeof *f->blocks);
  f->blocks[f->len++] = (CirBlock){.scope = UINT32_MAX};
  return (CirId)f->len;
}
uint32_t cir_push_scope(CirFn *f, uint32_t parent) {
  if (!f || parent > f->nscopes || f->nscopes >= UINT32_MAX - 2u) return 0;
  uint32_t id = f->nscopes + 1u;
  if (id >= f->scope_cap) {
    uint32_t ncap = f->scope_cap ? f->scope_cap * 2u : 16u;
    if (ncap <= id) ncap = id + 1u;
    uint32_t *p = realloc(f->scope_parent, (size_t)ncap * sizeof *p);
    if (!p) return 0;
    if (!f->scope_cap) p[0] = 0;
    f->scope_parent = p;
    f->scope_cap = ncap;
  }
  f->scope_parent[id] = parent;
  f->nscopes = id;
  return id;
}
uint32_t cir_scope_lca(const CirFn *f, uint32_t a, uint32_t b) {
  if (!f || !f->scope_parent || !a || !b || a > f->nscopes || b > f->nscopes) return 0;
  while (a != b) {
    if (a > b) a = f->scope_parent[a];
    else b = f->scope_parent[b];
  }
  return a;
}
void cir_set_local_scope(CirFn *f, CirId id, uint32_t scope) {
  if (!f || !id || scope > f->nscopes) return;
  if (id >= f->local_scope_cap) {
    uint32_t ncap = f->local_scope_cap ? f->local_scope_cap : 32u;
    while (ncap <= id) {
      if (ncap > UINT32_MAX / 2u) return;
      ncap *= 2u;
    }
    uint32_t *p = realloc(f->local_scope, (size_t)ncap * sizeof *p);
    if (!p) return;
    memset(p + f->local_scope_cap, 0, (size_t)(ncap - f->local_scope_cap) * sizeof *p);
    f->local_scope = p;
    f->local_scope_cap = ncap;
  }
  f->local_scope[id] = scope;
}
static bool terminator(CirOp op) {
  return (op>=CIR_JUMP&&op<=CIR_UNREACHABLE) || op == CIR_INDIRECT_JUMP
      || op == CIR_SWITCH || op == CIR_SOURCE_UNREACHABLE;
}
/* A block which starts with a terminator is already closed; only entry
   locals may be inserted before an existing terminator. Load/local-leading
   blocks usually grow beyond four instructions on real C translation units.
   Keep the old small reserve for other shapes. */
static size_t first_block_capacity(CirId block,CirOp first) {
  if (block!=1&&terminator(first))return 1;
  return first == CIR_LOAD || first == CIR_LOCAL ? 8 : 4;
}

/* Narrow exact source coercions, not inferred from CirType. Two ordinary
 * named fields at offsets 0/8; no bitfields, nested/packed/qualified layouts.
 * Size/alignment/class are rechecked at the LLVM adapter boundary. */
static unsigned old_llvm_shape(const Type *t) {
  if (!t||t->kind!=TY_STRUCT||t->incomplete||t->size!=16||t->align!=8||
     t->is_volatile||t->is_atomic||t->address_space||t->transparent_union||
     (fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))return CIR_LLVM_SHAPE_NONE;
  const Field *a = t->fields, *b = a ? a->next : NULL;
  if (!a||!b||b->next||!a->name||!b->name||a->offset||b->offset!=8||
     a->pending.bit||b->pending.bit||a->bit_width||b->bit_width||
     a->bit_offset||b->bit_offset||a->pending.packed||b->pending.packed)return CIR_LLVM_SHAPE_NONE;
  const Type *x = a->type, *y = b->type;
  if (x->is_volatile||x->is_atomic||x->address_space||y->is_volatile||y->is_atomic||y->address_space)
  return CIR_LLVM_SHAPE_NONE;
  bool xi = x->kind == TY_INT && x->size == 8 && x->bits == 64 && x->align == 8;
  bool yi = y->kind == TY_INT && y->size == 8 && y->bits == 64 && y->align == 8;
  bool y32 = y->kind == TY_INT && y->size == 4 && y->bits == 32
      && y->align == 4;
  if (xi&&yi)return CIR_LLVM_SHAPE_PAIR;
  if (xi&&y32)return CIR_LLVM_SHAPE_I64_I32;
  if (x->kind==TY_PTR&&x->size==8&&x->align==8&&y32)return CIR_LLVM_SHAPE_PTR_I32;
  return CIR_LLVM_SHAPE_NONE;
}
/* Only source-proven plain storage may enter this transport. Memory-class
 * aggregates may contain nested ordinary arrays/records. */
static bool llvm_plain_storage(const Type *t,unsigned depth) {
  if (!t||depth>32||t->incomplete||t->is_volatile||t->is_atomic||t->address_space||
     t->transparent_union||!t->size||!t->align||t->align>16)return false;
  switch (t->kind) {
    case TY_INT : case TY_ENUM : case TY_BOOL : return t->size <= 8;
    case TY_PTR : return t->size == 8;
    case TY_FLOAT : return t->bits == 32 || t->bits == 64;
    case TY_ARRAY : return t->count && llvm_plain_storage(t->base,depth+1);
    case TY_STRUCT : case TY_UNION :
    for (const Field *f=t->fields;f;f=f->next) {
      if (f->pending.bit||f->bit_width||f->bit_offset||!llvm_plain_storage(f->type,depth+1))return false;
    }
    return t->fields != NULL;
    case TY_VECTOR : return t->size == 16 && llvm_plain_storage(t->base,depth+1);
    default : return false;
  }
}
static unsigned llvm_vector_piece(const Type *t) {
  if (t->kind!=TY_VECTOR||t->size!=16||!t->base)return 0;
  if (t->base->kind==TY_FLOAT)return t->base->bits == 32
      ? AIR_LC_V4F32 : t->base->bits == 64 ? AIR_LC_V2F64 : 0;
  if (t->base->kind!=TY_INT)return 0;
  switch (t->base->size) {
    case 1 : return AIR_LC_V16I8;
    case 2 : return AIR_LC_V8I16;
    case 4 : return AIR_LC_V4I32;
    case 8 : return AIR_LC_V2I64;
    default : return 0;
  }
}
/* A source lane is described before choosing an LLVM ABI coercion. Keep
 * the first exact leaf, number of leaves and occupied bytes; padding is
 * never mistaken for a second register. Union branches are examined
 * independently and admitted only if all alternatives fit the coercion. */
typedef struct {
  unsigned first, first_off, count, nfloat, last;
  bool opaque;
} LlvmShapeLane;
static bool llvm_shape_add(LlvmShapeLane lanes[2],unsigned off,unsigned piece) {
  if (piece==AIR_LC_V2F32)return llvm_shape_add(lanes,off,AIR_LC_FLOAT)
      && llvm_shape_add(lanes,off+4,AIR_LC_FLOAT);
  unsigned n = air_lc_piece_size(piece), j = off / 8, a = off % 8;
  if (!piece||piece>=AIR_LC_V16I8||j>1||a+n>8)return false;
  LlvmShapeLane *l = lanes+j;
  if (l->count&&a<l->last)return false;
  if (!l->count) {
    l->first = piece;
    l->first_off = a;
  }
  l->count++;
  l->nfloat += piece == AIR_LC_FLOAT || piece == AIR_LC_DOUBLE;
  l->last = a+n;
  return true;
}
static unsigned llvm_shape_piece(const LlvmShapeLane *l,unsigned cls,unsigned width) {
  if (!cls)return l->count ? UINT_MAX : 0;
  if (!l->count||!width||width>8||l->last>width)return UINT_MAX;
  if (cls==AIR_ABI_SSE) {
    if (l->nfloat!=l->count||l->first_off)return UINT_MAX;
    if (l->count==1)return l->first;
    if (l->count==2&&l->first==AIR_LC_FLOAT&&l->last==8)return AIR_LC_V2F32;
    return UINT_MAX;
  }
  if (cls!=AIR_ABI_INTEGER)return UINT_MAX;
  if (l->count==1&&!l->first_off&&!l->opaque&&l->first<=AIR_LC_PTR)return l->first;
  return width;
}
static bool llvm_shape_scan(const Type *t,unsigned off,LlvmShapeLane lanes[2],unsigned depth);
/* Native source classification proves merged SysV classes; this helper
 * additionally proves the exact observable lane widths. Ambiguous pointer
 * reinterpretation and union SSE alternatives where the selected source
 * layout discards live high bits remain outside the profile. */
static bool llvm_union_pieces(const Type *t,unsigned pieces[2],unsigned *opaque,unsigned depth) {
  CirType ct = cir_type(t);
  if (!ct.abi||ct.abi==AIR_ABI_SSE128||ct.flags||t->size>16||depth>32||
     (fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))return false;
  const Field *selected = NULL;
  for (const Field *f=t->fields;f;f=f->next) {
    if (!f->name||f->offset||f->type->size>t->size||f->pending.packed||f->pending.bit||f->bit_width||f->bit_offset)return false;
    if (!selected||f->type->align>selected->type->align||
       (f->type->align==selected->type->align&&f->type->size>selected->type->size))selected =
        f;
  }
  if (!selected)return false;
  unsigned same[2] = {0}, chosen[2] = {0}, maxsize[2] = {0}, seen[2] = {0},
      pointer[2] = {0}, nonptr[2] = {0};
  for (const Field *f=t->fields;f;f=f->next) {
    LlvmShapeLane alt[2] = {{0}};
    if (!llvm_shape_scan(f->type,0,alt,depth+1))return false;
    for (unsigned j=0;j<2;j++) {
      unsigned cls = (ct.abi >> (j*2))&3;
      if (!alt[j].count)continue; /* Alternative has no live bytes in this lane. */
      if (!cls||f->type->size<=j*8)return false;
      unsigned w = f->type->size-j*8;
      if (w>8)w = 8;
      unsigned own = alt[j].count == alt[j].nfloat
          ? AIR_ABI_SSE : AIR_ABI_INTEGER;
      unsigned piece = llvm_shape_piece(alt+j,own,w);
      if (!piece||piece==UINT_MAX)return false;
      if (!seen[j]++)same[j] = piece;
      else if (same[j]!=piece)same[j] = UINT_MAX;
      unsigned sz = air_lc_piece_size(piece);
      if (sz>maxsize[j])maxsize[j] = sz;
      pointer[j] += piece == AIR_LC_PTR;
      nonptr[j] += piece != AIR_LC_PTR;
      if (f==selected) {
        chosen[j] = piece;
        if (opaque&&(alt[j].count>1||alt[j].opaque))*opaque |= 1u << j;
      }
    }
  }
  for (unsigned j=0;j<2;j++) {
    unsigned cls = (ct.abi >> (j*2))&3;
    if (!cls) {
      pieces[j] = 0;
      continue;
    }
    if (!chosen[j]||!seen[j]||(pointer[j]&&nonptr[j]))return false;
    if (cls==AIR_ABI_INTEGER) {
      unsigned w = t->size-j*8;
      if (w>8)w = 8;
      if (same[j]!=UINT_MAX&&same[j]&&same[j]<=AIR_LC_PTR)pieces[j] = same[j];
      else if (!pointer[j])pieces[j] = w;
      else return false;
    } else if (cls==AIR_ABI_SSE) {
      if (!chosen[j]||chosen[j]<AIR_LC_FLOAT||air_lc_piece_size(chosen[j])<maxsize[j])return false;
      /* Compilers agree on full-width double vs paired float alternatives
       * when the maximum-alignment member proves the selected type. */
      if (same[j]==UINT_MAX&&chosen[j]!=AIR_LC_DOUBLE&&chosen[j]!=AIR_LC_V2F32)return false;
      pieces[j] = chosen[j];
    } else return false;
  }
  return true;
}
static bool llvm_shape_scan(const Type *t,unsigned off,LlvmShapeLane lanes[2],unsigned depth) {
  if (depth>32||!t->size||t->size>16||off>16-t->size||!t->align||off%t->align)return false;
  if (t->kind==TY_STRUCT) {
    if (fe_tag_attrs(t)&&fe_tag_attrs(t)->packed)return false;
    for (const Field *f=t->fields;f;f=f->next) {
      if (!f->name||f->pending.packed||f->pending.bit||f->bit_width||f->bit_offset||
         f->offset>t->size||f->type->size>t->size-f->offset||
         !llvm_shape_scan(f->type,off+f->offset,lanes,depth+1))return false;
    }
    return true;
  }
  if (t->kind==TY_ARRAY) {
    if (!t->base||!t->base->size||t->count>16/t->base->size||t->size!=t->count*t->base->size)return false;
    for (unsigned j=0;j<t->count;j++)if (!llvm_shape_scan(t->base,off+j*t->base->size,lanes,depth+1))return false;
    return true;
  }
  if (t->kind==TY_UNION) {
    unsigned p[2], opaque = 0;
    if (!llvm_union_pieces(t,p,&opaque,depth+1))return false;
    for (unsigned j=0;j<2;j++)if (p[j]) {
      if (!llvm_shape_add(lanes,off+j*8,p[j]))return false;
      /* A composite selected union member is not one narrow scalar leaf.
       * Preserve the complete enclosing INTEGER eightbyte span, including
       * any trailing padding, rather than invent a narrower LLVM type. */
      if ((opaque&(1u<<j))&&p[j]<=8)lanes[(off+j*8) / 8].opaque = true;
    }
    return true;
  }
  unsigned piece = 0;
  if (t->kind==TY_PTR)piece = AIR_LC_PTR;
  else if (t->kind==TY_FLOAT)piece = t->bits == 32
      ? AIR_LC_FLOAT : t->bits == 64 ? AIR_LC_DOUBLE : 0;
  else if (t->kind==TY_BOOL)piece = 1;
  else if ((t->kind==TY_INT||t->kind==TY_ENUM)&&t->bits==8*t->size&&t->size<=8)piece =
      t->size;
  return piece && llvm_shape_add(lanes,off,piece);
}
static const Type *llvm_sseup_leaf(const Type *t) {
  for (unsigned depth=0;depth<32;depth++) {
    if (t->kind==TY_VECTOR)return t;
    if (t->kind==TY_STRUCT&&t->fields&&!t->fields->next&&!t->fields->offset&&
       t->fields->type->size==t->size&&!(fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))t =
        t->fields->type;
    else if (t->kind==TY_ARRAY&&t->count==1&&t->base->size==t->size)t = t->base;
    else return NULL;
  }
  return NULL;
}
uint32_t cir_llvm_shape(const Type *t) {
  unsigned old = old_llvm_shape(t);
  if (old)return old;
  if (!t||(t->kind!=TY_STRUCT&&t->kind!=TY_UNION&&t->kind!=TY_VECTOR)||
     !llvm_plain_storage(t,0)||t->size>AIR_SMALL_COPY_MAX)return 0;
  CirType ct = cir_type(t);
  if (ct.kind!=CIR_AGG||(ct.flags&~CIR_BY_MEMORY))return 0;
  if ((ct.flags&CIR_BY_MEMORY)&&!ct.abi)return air_lc_memory(AIR_LC_MEM,t->size,t->align);
  if (ct.abi==AIR_ABI_SSE128&&t->size==16) {
    const Type *v = llvm_sseup_leaf(t);
    unsigned p = v ? llvm_vector_piece(v) : 0;
    return p ? air_lc_reg(16,t->align,p,0) : 0;
  }
  if (t->align>8||t->size>16||!ct.abi)return 0;
  unsigned pieces[2] = {0};
  if (t->kind==TY_UNION) {
    if (!llvm_union_pieces(t,pieces,NULL,0))return 0;
  }
  else {
    LlvmShapeLane lanes[2] = {{0}};
    if (!llvm_shape_scan(t,0,lanes,0))return 0;
    for (unsigned j=0;j<2;j++) {
      unsigned cls = (ct.abi >> (j*2))&3;
      unsigned w = t->size > j*8 ? t->size-j*8 : 0;
      if (w>8)w = 8;
      pieces[j] = llvm_shape_piece(lanes+j,cls,w);
      if (pieces[j]==UINT_MAX)return 0;
    }
  }
  return pieces[0] ? air_lc_reg(t->size,t->align,pieces[0],pieces[1]) : 0;
}
uint32_t cir_llvm_call_shapes(CirModule *m,const uint32_t *shapes,size_t n) {
  if (m->llvm_ncall_shapes>=UINT32_MAX)fe_error((SrcLoc){0},"too many LLVM call ABI descriptors");
  uint32_t *copy = fe_alloc(n*sizeof *copy);
  memcpy(copy,shapes,n*sizeof *copy);
  m->llvm_call_shapes = grow(m->llvm_call_shapes,&m->llvm_call_shape_cap,m->llvm_ncall_shapes,sizeof *m->llvm_call_shapes);
  m->llvm_call_shapes[m->llvm_ncall_shapes++] = (CirLLVMCallShape){copy, n};
  return (uint32_t)m->llvm_ncall_shapes;
}
CirCall *cir_call_alloc(size_t nargs, size_t nfixed, bool with_types) {
  if (nargs > UINT32_MAX || nfixed > nargs) fe_error((SrcLoc){0}, "CIR: too many call arguments");
  if (!nargs) return NULL;
  /* Pack CirCall header, optional CirType array, and CirId array into one allocation. */
  if (with_types && nargs > SIZE_MAX / sizeof(CirType))
  fe_error((SrcLoc){0}, "CIR: call argument table overflow");
  size_t types_bytes = with_types ? nargs * sizeof (CirType) : 0;
  if (types_bytes > SIZE_MAX - sizeof(CirCall) ||
      nargs > (SIZE_MAX - sizeof(CirCall) - types_bytes) / sizeof(CirId))
  fe_error((SrcLoc){0}, "CIR: call argument table overflow");
  size_t total = sizeof (CirCall) + types_bytes + nargs * sizeof (CirId);
  char *raw = fe_alloc(total);
  CirCall *c = (CirCall *)raw;
  char *p = raw + sizeof (CirCall);
  if (with_types) {
    c->arg_types = (CirType *)p;
    p += types_bytes;
  }
  c->args = (CirId *)p;
  c->nargs = (unsigned)nargs;
  c->nfixed = (unsigned)nfixed;
  c->native_ieee_fma = false;
  c->contracted_expression = false;
  return c;
}
CirCall *cir_call_remap_args(const CirCall *call, const CirId *ids) {
  CirCall *copy = cir_call_alloc(call->nargs, call->nfixed, call->arg_types != NULL);
  if (!copy) return NULL;
  copy->source_cold = call->source_cold;
  for (unsigned z = 0; z < call->nargs; z++) {
    copy->args[z] = ids[call->args[z]];
    if (call->arg_types) copy->arg_types[z] = call->arg_types[z];
  }
  return copy;
}
CirId cir_push(CirFn *f, CirId block, CirInst inst) {
  if (!block || block>f->len) fe_error(inst.loc,"CIR: invalid block");
  CirBlock *b = &f->blocks[block-1];
  if (b->len && terminator(b->inst[b->len-1].op))
  fe_error(inst.loc,"CIR: instruction after terminator");
  bool value = inst.type.kind != CIR_VOID && inst.op != CIR_STORE
      && inst.op != CIR_COPY && !terminator(inst.op);
  if (value && f->next_id==UINT_MAX) fe_error(inst.loc,"CIR: too many values");
  inst.id = value ? f->next_id++ : 0;
  if (b->len==b->cap) {
    size_t n = b->cap ? b->cap*2 : first_block_capacity(block,inst.op);
    if (b->cap>SIZE_MAX/2||n>SIZE_MAX/sizeof *b->inst)fe_error(inst.loc,"CIR: vector size overflow");
    void *p = realloc(b->inst,n*sizeof *b->inst);
    if (!p)fe_error(inst.loc,"CIR: out of memory");
    b->inst = p;
    b->cap = n;
  }
  b->inst[b->len++] = inst;
  return inst.id;
}
/* Hoist fixed-size CIR_LOCAL allocations into entry block 1 (before its
 * terminator, if already closed) so locals from inlined helpers and inner
 * blocks qualify for entry-block mem2reg (promote_entry_locals) and frame
 * rematerialization instead of staying pinned to stack memory in loops. */
CirId cir_push_entry_local(CirFn *f, CirInst inst) {
  if (!f->len) fe_error(inst.loc,"CIR: invalid entry block");
  CirBlock *b = &f->blocks[0];
  if (f->next_id==UINT_MAX) fe_error(inst.loc,"CIR: too many values");
  inst.id = f->next_id++;
  if (b->len==b->cap) {
    size_t n = b->cap ? b->cap*2 : first_block_capacity(1,inst.op);
    if (b->cap>SIZE_MAX/2||n>SIZE_MAX/sizeof *b->inst)fe_error(inst.loc,"CIR: vector size overflow");
    void *p = realloc(b->inst,n*sizeof *b->inst);
    if (!p)fe_error(inst.loc,"CIR: out of memory");
    b->inst = p;
    b->cap = n;
  }
  if (b->len && terminator(b->inst[b->len-1].op)) {
    b->inst[b->len] = b->inst[b->len-1];
    b->inst[b->len-1] = inst;
    b->len++;
  } else {
    b->inst[b->len++] = inst;
  }
  return inst.id;
}
/* Direct scalar self recursion is a loop, not an ABI sibling jump.
 * Start with pure integer bodies: no object lifetime, address escape, asm,
 * nonlocal control transfer, indirect call, or frame observation can occur.
 * All arguments are evaluated before any new parameter home is overwritten. */
static bool cir_tail_word(CirType t) {
  return t.kind == CIR_INT && t.bits == 64 && t.size == 8 && t.align <= 8
      && !t.abi && !(t.flags&~CIR_UNSIGNED);
}
static bool cir_tail_self(CirFn *f,const CirModule *m,bool bound) {
  if (f->weak||f->noipa||f->variadic||f->has_alloca||f->ms_abi||f->gnu_setjmp||
     f->nparams==0||f->nparams>6||f->len<2||f->len>64||
     f->next_id>UINT_MAX-2*f->nparams||!cir_tail_word(f->result))
  return false;
  const CirVisibility *vis = cir_symbol_visibility(m,f->name);
  if (!f->internal&&!bound&&(!vis||(vis->visibility!=FE_VIS_HIDDEN&&
        vis->visibility!=FE_VIS_INTERNAL&&vis->visibility!=FE_VIS_PROTECTED)))return false;
  for (size_t p=0;p<f->nparams;p++)if (!cir_tail_word(f->params[p]))return false;
  unsigned seen = 0, tails = 0;
  for (size_t b=0;b<f->len;b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k=0;k<bb->len;k++) {
      const CirInst *i = &bb->inst[k];
      switch (i->op) {
        case CIR_PARAM : {
          if (b||i->imm>=f->nparams||!cir_tail_word(i->type)||
           (seen&(1u<<i->imm)))return false;
          seen |= 1u << i->imm;
          break;
        }
        case CIR_CONST : case CIR_CAST : case CIR_ADD : case CIR_SUB : case CIR_MUL :
        case CIR_DIV : case CIR_MOD : case CIR_SHL : case CIR_SHR : case CIR_AND :
        case CIR_OR : case CIR_XOR : case CIR_NEG : case CIR_BNOT :
        case CIR_EQ : case CIR_NE : case CIR_LT : case CIR_LE : case CIR_GT : case CIR_GE :
        if (i->type.kind!=CIR_INT||i->type.bits>64||
           (i->type.flags&~(CIR_UNSIGNED|CIR_BOOL)))return false;
        break;
        case CIR_JUMP : case CIR_BRANCH : case CIR_RETURN : break;
        case CIR_CALL : {
          if (!i->sym||strcmp(i->sym,f->name)||i->a||
           (i->call_flags&~CIR_CALL_PRIVATE_DIRECT)||!cir_tail_word(i->type)||
           i->type.flags!=f->result.flags||cir_nargs(i)!=f->nparams||
           k+2!=bb->len||bb->inst[k+1].op!=CIR_RETURN||
           bb->inst[k+1].a!=i->id)return false;
          const CirType *types = cir_arg_types(i);
          if (!types)return false;
          for (size_t p=0;p<f->nparams;p++)
          if (!cir_tail_word(types[p])||types[p].flags!=f->params[p].flags)return false;
          tails++;
          break;
        }
        default : return false;
      }
    }
  }
  if (!tails)return false;
  /* The old body is retained with its original value identities. Entry 1
   * defines the new private homes; old entry 1 becomes loop header 2. */
  CirBlock *blocks = calloc(f->len+1,sizeof *blocks);
  if (!blocks)return false;
  memcpy(blocks+1,f->blocks,f->len*sizeof *blocks);
  free(f->blocks);
  f->blocks = blocks;
  f->cap = ++f->len;
  CirType ptr = {
    .kind = CIR_PTR, .bits = 64, .size = 8, .align = 8
  };
  CirId home[6] = {0};
  for (size_t p=0;p<f->nparams;p++) {
    home[p] = cir_push(f,1,(CirInst){.op=CIR_LOCAL,.type=ptr,.loc=f->loc,.imm=8,.hi=8,
        .subop=CIR_LOCAL_NO_ESCAPE|CIR_LOCAL_SCALAR});
    CirId param = cir_push(f,1,(CirInst){.op=CIR_PARAM,.type=f->params[p],.loc=f->loc,.imm=p});
    cir_push(f,1,(CirInst){.op=CIR_STORE,.type=f->params[p],.loc=f->loc,.a=home[p],.b=param});
  }
  cir_push(f,1,(CirInst){.op=CIR_JUMP,.loc=f->loc,.yes=2});
  for (size_t b=1;b<f->len;b++) {
    CirBlock *bb = &f->blocks[b];
    for (size_t k=0;k<bb->len;k++) {
      CirInst *i = &bb->inst[k];
      if (i->op==CIR_PARAM) {
        *i = (CirInst){
          .op = CIR_LOAD, .id = i->id, .type = i->type, .loc = i->loc,
          .a = home[i->imm]
        };
      } else if (i->op==CIR_JUMP||i->op==CIR_BRANCH) {
        ++i->yes;
        if (i->op==CIR_BRANCH)++i->no;
      } else if (i->op==CIR_CALL) {
        CirId arg[6];
        SrcLoc loc = i->loc;
        for (size_t p=0;p<f->nparams;p++)arg[p] = cir_arg(i,p);
        bb->len = k;
        for (size_t p=0;p<f->nparams;p++)
        cir_push(f,(CirId)b+1,(CirInst){.op=CIR_STORE,.type=f->params[p],
            .loc=loc,.a=home[p],.b=arg[p]});
        cir_push(f,(CirId)b+1,(CirInst){.op=CIR_JUMP,.loc=loc,.yes=2});
        break;
      }
    }
  }
  return true;
}

unsigned cir_optimize_self_tail_loops(CirModule *m,bool bound) {
  if (m->file_asm.len||m->nlinks)return 0;
  unsigned changed = 0;
  for (size_t j=0;j<m->len;j++)changed += cir_tail_self(m->fns[j],m,bound);
  return changed;
}

/* Reuse the existing branch/forwarder discovery for explicitly marked
 * source UB. Legacy CIR used CIR_UNREACHABLE for both traps and source UB;
 * retain that legacy policy only when the distinct source option is off.
 * In source-only mode, a real CIR_UNREACHABLE trap can never authorize a fold.
 * Keep the original label/indirect-jump restrictions and condition values. */
static void cir_optimize_unreachable_branches_policy(CirModule *m,bool source_only) {
  for (size_t fi=0; fi<m->len; fi++) {
    CirFn *f = m->fns[fi];
    if (!f || f->len<2) continue;
    bool skip = false;
    for (size_t b=0; b<f->len && !skip; b++) {
      const CirBlock *blk = &f->blocks[b];
      for (size_t k=0; k<blk->len; k++)
      if (blk->inst[k].op==CIR_LABEL_MARK || blk->inst[k].op==CIR_INDIRECT_JUMP)
      {
        skip = true;
        break;
      }
    }
    if (skip) continue;
    unsigned char *trap = calloc(f->len, 1);
    if (!trap) continue;
    for (size_t b=0; b<f->len; b++) {
      const CirBlock *blk = &f->blocks[b];
      /* Preserve upstream explicit-trap subop when using the legacy path;
       * experimental source-only folding consumes exclusively the typed marker. */
      if (blk->len==1 && (source_only?blk->inst[0].op==CIR_SOURCE_UNREACHABLE:
          blk->inst[0].op==CIR_UNREACHABLE && !blk->inst[0].subop)) trap[b] = 1;
    }
    for (int pass=0; pass<3; pass++) {
      bool prop = false;
      for (size_t b=0; b<f->len; b++) {
        if (trap[b]) continue;
        const CirBlock *blk = &f->blocks[b];
        if (blk->len==1 && blk->inst[0].op==CIR_JUMP &&
            blk->inst[0].yes>=1 && blk->inst[0].yes<=f->len &&
            trap[blk->inst[0].yes-1]) {
          trap[b] = 1;
          prop = true;
        }
      }
      if (!prop) break;
    }
    for (size_t b=0; b<f->len; b++) {
      CirBlock *blk = &f->blocks[b];
      if (!blk->len) continue;
      CirInst *t = &blk->inst[blk->len-1];
      if (t->op!=CIR_BRANCH) continue;
      bool y = t->yes >= 1 && t->yes <= f->len && trap[t->yes-1];
      bool n = t->no >= 1 && t->no <= f->len && trap[t->no-1];
      if (y && !n) {
        t->op = CIR_JUMP;
        t->yes = t->no;
        t->no = 0;
        t->a = 0;
        if (source_only)f->early_source_assumes++;
      } else if (n && !y) {
        t->op = CIR_JUMP;
        t->no = 0;
        t->a = 0;
        if (source_only)f->early_source_assumes++;
      }
    }
    free(trap);
  }
}
void cir_optimize_unreachable_branches(CirModule *m) {
  cir_optimize_unreachable_branches_policy(m,false);
}
void cir_optimize_source_unreachable_branches(CirModule *m) {
  cir_optimize_unreachable_branches_policy(m,true);
}
void cir_add_data(CirModule *m, CirData data) {
  m->data = grow(m->data,&m->datacap,m->ndata,sizeof *m->data);
  m->data[m->ndata++] = data;
}
void cir_add_link(CirModule *m, CirLink link) {
  m->links = grow(m->links,&m->linkcap,m->nlinks,sizeof *m->links);
  m->links[m->nlinks++] = link;
}
/* Keep the authoring-order vector as the single source of truth. Unindexed
 * modules (including directly decoded full-CIR units) remain valid. Slots
 * carry one-based indices, not addresses invalidated on vector growth. */
static size_t visibility_slot(const CirModule *m,const char *name) {
  size_t mask = m->visibility_slots_cap-1u, h = (size_t)cir_name_hash(name)&mask;
  while (m->visibility_slots[h]&&strcmp(m->visibility[m->visibility_slots[h]-1u].name,name))
  h = (h+1u)&mask;
  return h;
}
static size_t visibility_find(const CirModule *m,const char *name) {
  if (m->visibility_slots_cap)return m->visibility_slots[visibility_slot(m,name)];
  for (size_t i=0;i<m->nvisibility;i++)if (!strcmp(m->visibility[i].name,name))return i+1u;
  return 0;
}
const CirVisibility *cir_symbol_visibility(const CirModule *m,const char *name) {
  size_t hit = visibility_find(m,name);
  return hit ? &m->visibility[hit-1u] : NULL;
}
void cir_add_visibility(CirModule *m,CirVisibility attr,SrcLoc loc) {
  size_t found = visibility_find(m,attr.name);
  if (found) {
    CirVisibility *v = &m->visibility[found-1u];
    if (v->visibility!=attr.visibility)
    fe_error(loc,"conflicting visibility for ELF symbol '%s'",attr.name);
    v->weak_undefined |= attr.weak_undefined;
    return;
  }
  m->visibility = grow(m->visibility,&m->visibilitycap,m->nvisibility,sizeof *m->visibility);
  m->visibility[m->nvisibility++] = attr;
  if (m->nvisibility<16)return;
  if (m->nvisibility>m->visibility_slots_cap/2u) {
    size_t cap = 32u;
    while (m->nvisibility>cap/2u) {
      if (cap>SIZE_MAX/2u/sizeof(size_t))fe_error(loc,"CIR: visibility index too large");
      cap *= 2u;
    }
    free(m->visibility_slots);
    m->visibility_slots = fe_alloc(cap*sizeof *m->visibility_slots);
    m->visibility_slots_cap = cap;
    for (size_t i=0;i<m->nvisibility;i++) {
      size_t h = visibility_slot(m,m->visibility[i].name);
      if (!m->visibility_slots[h])m->visibility_slots[h] = i+1u;
    }
  } else {
    m->visibility_slots[visibility_slot(m,attr.name)] = m->nvisibility;
  }
}
#include "cir_verify.inc"
#include "cir_dump.inc"
