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
  if(!t->size)return true;
  if(off>width||t->size>width-off)return false;
  if(t->kind==TY_VECTOR){
    if(off||!(t->size==8||t->size==16||t->size==32||t->size==64))return false;
    if(t->size==width)*whole=true;
    return true;
  }
  if(t->kind==TY_FLOAT)
    return t->bits==128 ? off==0 : t->bits<=64 && off+t->size<=8;
  if(t->kind==TY_ARRAY){
    if(!t->base||!t->base->size)return false;
    for(size_t j=0;j<t->count;j++)
      if(!vector_overlay(t->base,off+j*t->base->size,width,whole))return false;
    return true;
  }
  if(t->kind==TY_STRUCT||t->kind==TY_UNION){
    for(const Field *f=t->fields;f;f=f->next){
      if(f->bit_width)return false;
      if(f->name||f->type->kind==TY_STRUCT||f->type->kind==TY_UNION)
        if(!vector_overlay(f->type,off+f->offset,width,whole))return false;
    }
    return true;
  }
  if(t->kind==TY_COMPLEX && t->base->size) {
    return vector_overlay(t->base,off,width,whole)&&vector_overlay(t->base,off+t->base->size,width,whole);
  }
  return false;
}
CirType cir_type(const Type *t) {
  if (!t) return (CirType){.kind=CIR_VOID,.bits=0,.size=0,.align=1,.flags=0};
  unsigned flags = (t->uns || t->kind == TY_POSIT ? CIR_UNSIGNED : 0) |
                   (t->is_volatile ? CIR_VOLATILE : 0) |
                   (t->is_atomic ? CIR_ATOMIC : 0);
  /* Scalar types never use the aggregate register/memory classifier. Keep
     that work, and its temporary ABI lanes, off the common expression path. */
  switch ((TypeKind)t->kind) {
  case TY_PTR: case TY_NULLPTR: case TY_FN: {
    unsigned width = fe_pointer_width();
    return (CirType){.kind=CIR_PTR,.flags=flags,.bits=width,.size=width/8,.align=width/8};
  }
  case TY_BOOL: case TY_INT: case TY_ENUM: case TY_POSIT:
    return (CirType){.kind=CIR_INT,.flags=flags | (fe_is_bool(t) ? CIR_BOOL : 0),
                     .bits=t->bits,.size=t->size,.align=t->align};
  case TY_FLOAT: case TY_VOID:
    return (CirType){.kind=t->kind == TY_VOID ? CIR_VOID : CIR_FLOAT,
                     .flags=flags | (t->kind == TY_FLOAT && t->float_family == FE_FLOAT_BF16 ? CIR_BFLOAT16 : 0),
                     .bits=t->bits,.size=t->size,.align=t->align};
  default: break;
  }
  /* The parser has already checked posit semantics and kept the ABI local.
     Only its opaque register/storage representation enters native CIR. */
  unsigned lanes[2]={0};
  bool abi_ok=fe_reflect_abi(t,lanes);
  bool by_memory=fe_reflect_abi_memory(t)||!abi_ok;
  bool whole=false,wide=(t->size==32||t->size==64)&&vector_overlay(t,0,t->size,&whole)&&whole;
  if(wide)by_memory=false;
  bool sse128=lanes[0]==AIR_REFLECT_ABI_SSE&&lanes[1]==AIR_REFLECT_ABI_SSEUP;
  /* A union can merge the low eightbyte with an INTEGER alternative.
     An orphan SSEUP then gets its own SSE slot (psABI post-merge cleanup). */
  if(lanes[1]==AIR_REFLECT_ABI_SSEUP)lanes[1]=AIR_REFLECT_ABI_SSE;
  bool x87=lanes[0]==AIR_REFLECT_ABI_X87&&lanes[1]==AIR_REFLECT_ABI_X87UP;
  bool complex_x87=t->kind==TY_COMPLEX&&t->base->bits==80&&t->base->size==16;
  /* Only a top-level complex x87 value gets the two-register result.
     A struct/union containing one is a normal memory-class aggregate. */
  if(!x87&&(lanes[0]>=AIR_REFLECT_ABI_X87||lanes[1]>=AIR_REFLECT_ABI_X87))by_memory=true;
  /* A complete X87/X87UP pair is passed on the stack, but returned in ST0.
     CIR_ABI_X87 encodes that whole result, not a packed per-lane class. */
  unsigned abi=wide?(t->size==64?CIR_ABI_ZMM512:CIR_ABI_AVX256):complex_x87?CIR_ABI_COMPLEX_X87:by_memory?0:x87?CIR_ABI_X87:sse128?CIR_ABI_SSE128:lanes[0]|(lanes[1]<<2);
  return (CirType){
    .kind=CIR_AGG,.flags=flags | (by_memory || x87 ? CIR_BY_MEMORY : 0),
    .abi=(uint8_t)abi,.bits=t->bits,.size=t->size,.align=t->align};
}
CirFn *cir_function(CirModule *m, const char *name, CirType result,
                    const CirType *params, size_t nparams, bool internal, bool variadic) {
  CirFn *f = fe_alloc(sizeof *f);
  *f = (CirFn){.name=name, .result=result, .nparams=nparams,
    .internal=internal, .variadic=variadic, .next_id=1};
  if (nparams > SIZE_MAX / sizeof *params) fe_error((SrcLoc){0},"CIR: too many parameters");
  if (nparams) {
    f->params=fe_alloc(nparams * sizeof *params);
    memcpy(f->params,params,nparams * sizeof *params);
  }
  m->fns=grow(m->fns,&m->cap,m->len,sizeof *m->fns);
  m->fns[m->len++]=f;
  return f;
}
CirId cir_block(CirFn *f) {
  if (f->len >= UINT_MAX) fe_error((SrcLoc){0}, "CIR: too many blocks");
  f->blocks=grow(f->blocks,&f->cap,f->len,sizeof *f->blocks);
  f->blocks[f->len++]=(CirBlock){.scope=UINT32_MAX};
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
  return (op>=CIR_JUMP&&op<=CIR_UNREACHABLE)||op==CIR_INDIRECT_JUMP||op==CIR_SWITCH||op==CIR_SOURCE_UNREACHABLE;
}
/* A block which starts with a terminator is already closed; only entry
   locals may be inserted before an existing terminator. Load/local-leading
   blocks usually grow beyond four instructions on real C translation units.
   Keep the old small reserve for other shapes. */
static size_t first_block_capacity(CirId block,CirOp first){
  if(block!=1&&terminator(first))return 1;
  return first==CIR_LOAD||first==CIR_LOCAL?8:4;
}

/* Narrow exact source coercions, not inferred from CirType. Two ordinary
 * named fields at offsets 0/8; no bitfields, nested/packed/qualified layouts.
 * Size/alignment/class are rechecked at the LLVM adapter boundary. */
static unsigned old_llvm_shape(const Type *t) {
  if(!t||t->kind!=TY_STRUCT||t->incomplete||t->size!=16||t->align!=8||
     t->is_volatile||t->is_atomic||t->address_space||t->transparent_union||
     (fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))return CIR_LLVM_SHAPE_NONE;
  const Field *a=t->fields,*b=a?a->next:NULL;
  if(!a||!b||b->next||!a->name||!b->name||a->offset||b->offset!=8||
     a->pending.bit||b->pending.bit||a->bit_width||b->bit_width||
     a->bit_offset||b->bit_offset||a->pending.packed||b->pending.packed)return CIR_LLVM_SHAPE_NONE;
  const Type *x=a->type,*y=b->type;
  if(x->is_volatile||x->is_atomic||x->address_space||y->is_volatile||y->is_atomic||y->address_space)
    return CIR_LLVM_SHAPE_NONE;
  bool xi=x->kind==TY_INT&&x->size==8&&x->bits==64&&x->align==8;
  bool yi=y->kind==TY_INT&&y->size==8&&y->bits==64&&y->align==8;
  bool y32=y->kind==TY_INT&&y->size==4&&y->bits==32&&y->align==4;
  if(xi&&yi)return CIR_LLVM_SHAPE_PAIR;
  if(xi&&y32)return CIR_LLVM_SHAPE_I64_I32;
  if(x->kind==TY_PTR&&x->size==8&&x->align==8&&y32)return CIR_LLVM_SHAPE_PTR_I32;
  return CIR_LLVM_SHAPE_NONE;
}
/* Only source-proven plain storage may enter this transport. Memory-class
 * aggregates may contain nested ordinary arrays/records. */
static bool llvm_plain_storage(const Type *t,unsigned depth){
  if(!t||depth>32||t->incomplete||t->is_volatile||t->is_atomic||t->address_space||
     t->transparent_union||!t->size||!t->align||t->align>16)return false;
  switch(t->kind){
  case TY_INT:case TY_ENUM:case TY_BOOL:return t->size<=8;
  case TY_PTR:return t->size==8;
  case TY_FLOAT:return t->bits==32||t->bits==64;
  case TY_ARRAY:return t->count&&llvm_plain_storage(t->base,depth+1);
  case TY_STRUCT:case TY_UNION:
    for(const Field *f=t->fields;f;f=f->next){
      if(f->pending.bit||f->bit_width||f->bit_offset||!llvm_plain_storage(f->type,depth+1))return false;
    }return t->fields!=NULL;
  case TY_VECTOR:return t->size==16&&llvm_plain_storage(t->base,depth+1);
  default:return false;
  }
}
static unsigned llvm_vector_piece(const Type *t){
  if(t->kind!=TY_VECTOR||t->size!=16||!t->base)return 0;
  if(t->base->kind==TY_FLOAT)return t->base->bits==32?AIR_LC_V4F32:t->base->bits==64?AIR_LC_V2F64:0;
  if(t->base->kind!=TY_INT)return 0;
  switch(t->base->size){case 1:return AIR_LC_V16I8;case 2:return AIR_LC_V8I16;
    case 4:return AIR_LC_V4I32;case 8:return AIR_LC_V2I64;default:return 0;}
}
/* A source lane is described before choosing an LLVM ABI coercion. Keep
 * the first exact leaf, number of leaves and occupied bytes; padding is
 * never mistaken for a second register. Union branches are examined
 * independently and admitted only if all alternatives fit the coercion. */
typedef struct {unsigned first,first_off,count,nfloat,last;bool opaque;} LlvmShapeLane;
static bool llvm_shape_add(LlvmShapeLane lanes[2],unsigned off,unsigned piece){
  if(piece==AIR_LC_V2F32)return llvm_shape_add(lanes,off,AIR_LC_FLOAT)&&llvm_shape_add(lanes,off+4,AIR_LC_FLOAT);
  unsigned n=air_lc_piece_size(piece),j=off/8,a=off%8;
  if(!piece||piece>=AIR_LC_V16I8||j>1||a+n>8)return false;
  LlvmShapeLane *l=lanes+j;
  if(l->count&&a<l->last)return false;
  if(!l->count){l->first=piece;l->first_off=a;}
  l->count++;l->nfloat+=piece==AIR_LC_FLOAT||piece==AIR_LC_DOUBLE;l->last=a+n;return true;
}
static unsigned llvm_shape_piece(const LlvmShapeLane *l,unsigned cls,unsigned width){
  if(!cls)return l->count?UINT_MAX:0;
  if(!l->count||!width||width>8||l->last>width)return UINT_MAX;
  if(cls==AIR_ABI_SSE){
    if(l->nfloat!=l->count||l->first_off)return UINT_MAX;
    if(l->count==1)return l->first;
    if(l->count==2&&l->first==AIR_LC_FLOAT&&l->last==8)return AIR_LC_V2F32;
    return UINT_MAX;
  }
  if(cls!=AIR_ABI_INTEGER)return UINT_MAX;
  if(l->count==1&&!l->first_off&&!l->opaque&&l->first<=AIR_LC_PTR)return l->first;
  return width;
}
static bool llvm_shape_scan(const Type *t,unsigned off,LlvmShapeLane lanes[2],unsigned depth);
/* Native source classification proves merged SysV classes; this helper
 * additionally proves the exact observable lane widths. Ambiguous pointer
 * reinterpretation and union SSE alternatives where the selected source
 * layout discards live high bits remain outside the profile. */
static bool llvm_union_pieces(const Type *t,unsigned pieces[2],unsigned *opaque,unsigned depth){
  CirType ct=cir_type(t);
  if(!ct.abi||ct.abi==AIR_ABI_SSE128||ct.flags||t->size>16||depth>32||
     (fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))return false;
  const Field *selected=NULL;
  for(const Field *f=t->fields;f;f=f->next){
    if(!f->name||f->offset||f->type->size>t->size||f->pending.packed||f->pending.bit||f->bit_width||f->bit_offset)return false;
    if(!selected||f->type->align>selected->type->align||
       (f->type->align==selected->type->align&&f->type->size>selected->type->size))selected=f;
  }
  if(!selected)return false;
  unsigned same[2]={0},chosen[2]={0},maxsize[2]={0},seen[2]={0},pointer[2]={0},nonptr[2]={0};
  for(const Field *f=t->fields;f;f=f->next){
    LlvmShapeLane alt[2]={{0}};
    if(!llvm_shape_scan(f->type,0,alt,depth+1))return false;
    for(unsigned j=0;j<2;j++){
      unsigned cls=(ct.abi>>(j*2))&3;
      if(!alt[j].count)continue; /* Alternative has no live bytes in this lane. */
      if(!cls||f->type->size<=j*8)return false;
      unsigned w=f->type->size-j*8;if(w>8)w=8;
      unsigned own=alt[j].count==alt[j].nfloat?AIR_ABI_SSE:AIR_ABI_INTEGER;
      unsigned piece=llvm_shape_piece(alt+j,own,w);
      if(!piece||piece==UINT_MAX)return false;
      if(!seen[j]++)same[j]=piece;else if(same[j]!=piece)same[j]=UINT_MAX;
      unsigned sz=air_lc_piece_size(piece);if(sz>maxsize[j])maxsize[j]=sz;
      pointer[j]+=piece==AIR_LC_PTR;nonptr[j]+=piece!=AIR_LC_PTR;
      if(f==selected){
        chosen[j]=piece;
        if(opaque&&(alt[j].count>1||alt[j].opaque))*opaque|=1u<<j;
      }
    }
  }
  for(unsigned j=0;j<2;j++){
    unsigned cls=(ct.abi>>(j*2))&3;
    if(!cls){pieces[j]=0;continue;}
    if(!chosen[j]||!seen[j]||(pointer[j]&&nonptr[j]))return false;
    if(cls==AIR_ABI_INTEGER){
      unsigned w=t->size-j*8;if(w>8)w=8;
      if(same[j]!=UINT_MAX&&same[j]&&same[j]<=AIR_LC_PTR)pieces[j]=same[j];
      else if(!pointer[j])pieces[j]=w;
      else return false;
    }else if(cls==AIR_ABI_SSE){
      if(!chosen[j]||chosen[j]<AIR_LC_FLOAT||air_lc_piece_size(chosen[j])<maxsize[j])return false;
      /* Compilers agree on full-width double vs paired float alternatives
       * when the maximum-alignment member proves the selected type. */
      if(same[j]==UINT_MAX&&chosen[j]!=AIR_LC_DOUBLE&&chosen[j]!=AIR_LC_V2F32)return false;
      pieces[j]=chosen[j];
    }else return false;
  }
  return true;
}
static bool llvm_shape_scan(const Type *t,unsigned off,LlvmShapeLane lanes[2],unsigned depth){
  if(depth>32||!t->size||t->size>16||off>16-t->size||!t->align||off%t->align)return false;
  if(t->kind==TY_STRUCT){
    if(fe_tag_attrs(t)&&fe_tag_attrs(t)->packed)return false;
    for(const Field *f=t->fields;f;f=f->next){
      if(!f->name||f->pending.packed||f->pending.bit||f->bit_width||f->bit_offset||
         f->offset>t->size||f->type->size>t->size-f->offset||
         !llvm_shape_scan(f->type,off+f->offset,lanes,depth+1))return false;
    }return true;
  }
  if(t->kind==TY_ARRAY){
    if(!t->base||!t->base->size||t->count>16/t->base->size||t->size!=t->count*t->base->size)return false;
    for(unsigned j=0;j<t->count;j++)if(!llvm_shape_scan(t->base,off+j*t->base->size,lanes,depth+1))return false;
    return true;
  }
  if(t->kind==TY_UNION){
    unsigned p[2],opaque=0;if(!llvm_union_pieces(t,p,&opaque,depth+1))return false;
    for(unsigned j=0;j<2;j++)if(p[j]){
      if(!llvm_shape_add(lanes,off+j*8,p[j]))return false;
      /* A composite selected union member is not one narrow scalar leaf.
       * Preserve the complete enclosing INTEGER eightbyte span, including
       * any trailing padding, rather than invent a narrower LLVM type. */
      if((opaque&(1u<<j))&&p[j]<=8)lanes[(off+j*8)/8].opaque=true;
    }
    return true;
  }
  unsigned piece=0;
  if(t->kind==TY_PTR)piece=AIR_LC_PTR;
  else if(t->kind==TY_FLOAT)piece=t->bits==32?AIR_LC_FLOAT:t->bits==64?AIR_LC_DOUBLE:0;
  else if(t->kind==TY_BOOL)piece=1;
  else if((t->kind==TY_INT||t->kind==TY_ENUM)&&t->bits==8*t->size&&t->size<=8)piece=t->size;
  return piece&&llvm_shape_add(lanes,off,piece);
}
static const Type *llvm_sseup_leaf(const Type *t){
  for(unsigned depth=0;depth<32;depth++){
    if(t->kind==TY_VECTOR)return t;
    if(t->kind==TY_STRUCT&&t->fields&&!t->fields->next&&!t->fields->offset&&
       t->fields->type->size==t->size&&!(fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))t=t->fields->type;
    else if(t->kind==TY_ARRAY&&t->count==1&&t->base->size==t->size)t=t->base;
    else return NULL;
  }return NULL;
}
uint32_t cir_llvm_shape(const Type *t){
  unsigned old=old_llvm_shape(t);if(old)return old;
  if(!t||(t->kind!=TY_STRUCT&&t->kind!=TY_UNION&&t->kind!=TY_VECTOR)||
     !llvm_plain_storage(t,0)||t->size>AIR_SMALL_COPY_MAX)return 0;
  CirType ct=cir_type(t);
  if(ct.kind!=CIR_AGG||(ct.flags&~CIR_BY_MEMORY))return 0;
  if((ct.flags&CIR_BY_MEMORY)&&!ct.abi)return air_lc_memory(AIR_LC_MEM,t->size,t->align);
  if(ct.abi==AIR_ABI_SSE128&&t->size==16){
    const Type *v=llvm_sseup_leaf(t);unsigned p=v?llvm_vector_piece(v):0;
    return p?air_lc_reg(16,t->align,p,0):0;
  }
  if(t->align>8||t->size>16||!ct.abi)return 0;
  unsigned pieces[2]={0};
  if(t->kind==TY_UNION){if(!llvm_union_pieces(t,pieces,NULL,0))return 0;}
  else {
    LlvmShapeLane lanes[2]={{0}};
    if(!llvm_shape_scan(t,0,lanes,0))return 0;
    for(unsigned j=0;j<2;j++){
      unsigned cls=(ct.abi>>(j*2))&3;
      unsigned w=t->size>j*8?t->size-j*8:0;if(w>8)w=8;
      pieces[j]=llvm_shape_piece(lanes+j,cls,w);if(pieces[j]==UINT_MAX)return 0;
    }
  }
  return pieces[0]?air_lc_reg(t->size,t->align,pieces[0],pieces[1]):0;
}
uint32_t cir_llvm_call_shapes(CirModule *m,const uint32_t *shapes,size_t n) {
  if(m->llvm_ncall_shapes>=UINT32_MAX)fe_error((SrcLoc){0},"too many LLVM call ABI descriptors");
  uint32_t *copy=fe_alloc(n*sizeof *copy);memcpy(copy,shapes,n*sizeof *copy);
  m->llvm_call_shapes=grow(m->llvm_call_shapes,&m->llvm_call_shape_cap,m->llvm_ncall_shapes,sizeof *m->llvm_call_shapes);
  m->llvm_call_shapes[m->llvm_ncall_shapes++]=(CirLLVMCallShape){copy,n};
  return (uint32_t)m->llvm_ncall_shapes;
}
CirCall *cir_call_alloc(size_t nargs, size_t nfixed, bool with_types) {
  if (nargs > UINT32_MAX || nfixed > nargs) fe_error((SrcLoc){0}, "CIR: too many call arguments");
  if (!nargs) return NULL;
  /* Pack CirCall header, optional CirType array, and CirId array into one allocation. */
  if (with_types && nargs > SIZE_MAX / sizeof(CirType))
    fe_error((SrcLoc){0}, "CIR: call argument table overflow");
  size_t types_bytes = with_types ? nargs * sizeof(CirType) : 0;
  if (types_bytes > SIZE_MAX - sizeof(CirCall) ||
      nargs > (SIZE_MAX - sizeof(CirCall) - types_bytes) / sizeof(CirId))
    fe_error((SrcLoc){0}, "CIR: call argument table overflow");
  size_t total = sizeof(CirCall) + types_bytes + nargs * sizeof(CirId);
  char *raw = fe_alloc(total);
  CirCall *c = (CirCall *)raw;
  char *p = raw + sizeof(CirCall);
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
  CirBlock *b=&f->blocks[block-1];
  if (b->len && terminator(b->inst[b->len-1].op))
    fe_error(inst.loc,"CIR: instruction after terminator");
  bool value=inst.type.kind!=CIR_VOID && inst.op!=CIR_STORE && inst.op!=CIR_COPY && !terminator(inst.op);
  if (value && f->next_id==UINT_MAX) fe_error(inst.loc,"CIR: too many values");
  inst.id=value ? f->next_id++ : 0;
  if(b->len==b->cap){
    size_t n=b->cap?b->cap*2:first_block_capacity(block,inst.op);
    if(b->cap>SIZE_MAX/2||n>SIZE_MAX/sizeof *b->inst)fe_error(inst.loc,"CIR: vector size overflow");
    void *p=realloc(b->inst,n*sizeof *b->inst);
    if(!p)fe_error(inst.loc,"CIR: out of memory");
    b->inst=p;b->cap=n;
  }
  b->inst[b->len++]=inst;
  return inst.id;
}
/* Hoist fixed-size CIR_LOCAL allocations into entry block 1 (before its
 * terminator, if already closed) so locals from inlined helpers and inner
 * blocks qualify for entry-block mem2reg (promote_entry_locals) and frame
 * rematerialization instead of staying pinned to stack memory in loops. */
CirId cir_push_entry_local(CirFn *f, CirInst inst) {
  if (!f->len) fe_error(inst.loc,"CIR: invalid entry block");
  CirBlock *b=&f->blocks[0];
  if (f->next_id==UINT_MAX) fe_error(inst.loc,"CIR: too many values");
  inst.id=f->next_id++;
  if(b->len==b->cap){
    size_t n=b->cap?b->cap*2:first_block_capacity(1,inst.op);
    if(b->cap>SIZE_MAX/2||n>SIZE_MAX/sizeof *b->inst)fe_error(inst.loc,"CIR: vector size overflow");
    void *p=realloc(b->inst,n*sizeof *b->inst);
    if(!p)fe_error(inst.loc,"CIR: out of memory");
    b->inst=p;b->cap=n;
  }
  if (b->len && terminator(b->inst[b->len-1].op)) {
    b->inst[b->len]=b->inst[b->len-1];
    b->inst[b->len-1]=inst;
    b->len++;
  } else {
    b->inst[b->len++]=inst;
  }
  return inst.id;
}
/* Direct scalar self recursion is a loop, not an ABI sibling jump.
 * Start with pure integer bodies: no object lifetime, address escape, asm,
 * nonlocal control transfer, indirect call, or frame observation can occur.
 * All arguments are evaluated before any new parameter home is overwritten. */
static bool cir_tail_word(CirType t){
  return t.kind==CIR_INT&&t.bits==64&&t.size==8&&t.align<=8&&!t.abi&&!(t.flags&~CIR_UNSIGNED);
}
static bool cir_tail_self(CirFn *f,const CirModule *m,bool bound){
  if(f->weak||f->noipa||f->variadic||f->has_alloca||f->ms_abi||f->gnu_setjmp||
     f->nparams==0||f->nparams>6||f->len<2||f->len>64||
     f->next_id>UINT_MAX-2*f->nparams||!cir_tail_word(f->result))
    return false;
  const CirVisibility *vis=cir_symbol_visibility(m,f->name);
  if(!f->internal&&!bound&&(!vis||(vis->visibility!=FE_VIS_HIDDEN&&
        vis->visibility!=FE_VIS_INTERNAL&&vis->visibility!=FE_VIS_PROTECTED)))return false;
  for(size_t p=0;p<f->nparams;p++)if(!cir_tail_word(f->params[p]))return false;
  unsigned seen=0,tails=0;
  for(size_t b=0;b<f->len;b++){
    const CirBlock *bb=&f->blocks[b];
    for(size_t k=0;k<bb->len;k++){
      const CirInst *i=&bb->inst[k];
      switch(i->op){
      case CIR_PARAM:{
        if(b||i->imm>=f->nparams||!cir_tail_word(i->type)||
           (seen&(1u<<i->imm)))return false;
        seen|=1u<<i->imm;break;
      }
      case CIR_CONST:case CIR_CAST:case CIR_ADD:case CIR_SUB:case CIR_MUL:
      case CIR_DIV:case CIR_MOD:case CIR_SHL:case CIR_SHR:case CIR_AND:
      case CIR_OR:case CIR_XOR:case CIR_NEG:case CIR_BNOT:
      case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:
        if(i->type.kind!=CIR_INT||i->type.bits>64||
           (i->type.flags&~(CIR_UNSIGNED|CIR_BOOL)))return false;
        break;
      case CIR_JUMP:case CIR_BRANCH:case CIR_RETURN:break;
      case CIR_CALL:{
        if(!i->sym||strcmp(i->sym,f->name)||i->a||
           (i->call_flags&~CIR_CALL_PRIVATE_DIRECT)||!cir_tail_word(i->type)||
           i->type.flags!=f->result.flags||cir_nargs(i)!=f->nparams||
           k+2!=bb->len||bb->inst[k+1].op!=CIR_RETURN||
           bb->inst[k+1].a!=i->id)return false;
        const CirType *types=cir_arg_types(i);
        if(!types)return false;
        for(size_t p=0;p<f->nparams;p++)
          if(!cir_tail_word(types[p])||types[p].flags!=f->params[p].flags)return false;
        tails++;break;
      }
      default:return false;
      }
    }
  }
  if(!tails)return false;
  /* The old body is retained with its original value identities. Entry 1
   * defines the new private homes; old entry 1 becomes loop header 2. */
  CirBlock *blocks=calloc(f->len+1,sizeof *blocks);
  if(!blocks)return false;
  memcpy(blocks+1,f->blocks,f->len*sizeof *blocks);
  free(f->blocks);f->blocks=blocks;f->cap=++f->len;
  CirType ptr={.kind=CIR_PTR,.bits=64,.size=8,.align=8};
  CirId home[6]={0};
  for(size_t p=0;p<f->nparams;p++){
    home[p]=cir_push(f,1,(CirInst){.op=CIR_LOCAL,.type=ptr,.loc=f->loc,.imm=8,.hi=8,
        .subop=CIR_LOCAL_NO_ESCAPE|CIR_LOCAL_SCALAR});
    CirId param=cir_push(f,1,(CirInst){.op=CIR_PARAM,.type=f->params[p],.loc=f->loc,.imm=p});
    cir_push(f,1,(CirInst){.op=CIR_STORE,.type=f->params[p],.loc=f->loc,.a=home[p],.b=param});
  }
  cir_push(f,1,(CirInst){.op=CIR_JUMP,.loc=f->loc,.yes=2});
  for(size_t b=1;b<f->len;b++){
    CirBlock *bb=&f->blocks[b];
    for(size_t k=0;k<bb->len;k++){
      CirInst *i=&bb->inst[k];
      if(i->op==CIR_PARAM){
        *i=(CirInst){.op=CIR_LOAD,.id=i->id,.type=i->type,.loc=i->loc,.a=home[i->imm]};
      }else if(i->op==CIR_JUMP||i->op==CIR_BRANCH){
        ++i->yes;if(i->op==CIR_BRANCH)++i->no;
      }else if(i->op==CIR_CALL){
        CirId arg[6];SrcLoc loc=i->loc;
        for(size_t p=0;p<f->nparams;p++)arg[p]=cir_arg(i,p);
        bb->len=k;
        for(size_t p=0;p<f->nparams;p++)
          cir_push(f,(CirId)b+1,(CirInst){.op=CIR_STORE,.type=f->params[p],
            .loc=loc,.a=home[p],.b=arg[p]});
        cir_push(f,(CirId)b+1,(CirInst){.op=CIR_JUMP,.loc=loc,.yes=2});
        break;
      }
    }
  }
  return true;
}

unsigned cir_optimize_self_tail_loops(CirModule *m,bool bound){
  if(m->file_asm.len||m->nlinks)return 0;
  unsigned changed=0;
  for(size_t j=0;j<m->len;j++)changed+=cir_tail_self(m->fns[j],m,bound);
  return changed;
}

/* Reuse the existing branch/forwarder discovery for explicitly marked
 * source UB. Legacy CIR used CIR_UNREACHABLE for both traps and source UB;
 * retain that legacy policy only when the distinct source option is off.
 * In source-only mode, a real CIR_UNREACHABLE trap can never authorize a fold.
 * Keep the original label/indirect-jump restrictions and condition values. */
static void cir_optimize_unreachable_branches_policy(CirModule *m,bool source_only) {
  for (size_t fi=0; fi<m->len; fi++) {
    CirFn *f=m->fns[fi];
    if (!f || f->len<2) continue;
    bool skip=false;
    for (size_t b=0; b<f->len && !skip; b++) {
      const CirBlock *blk=&f->blocks[b];
      for (size_t k=0; k<blk->len; k++)
        if (blk->inst[k].op==CIR_LABEL_MARK || blk->inst[k].op==CIR_INDIRECT_JUMP)
          { skip=true; break; }
    }
    if (skip) continue;
    unsigned char *trap=calloc(f->len, 1);
    if (!trap) continue;
    for (size_t b=0; b<f->len; b++) {
      const CirBlock *blk=&f->blocks[b];
      /* Preserve upstream explicit-trap subop when using the legacy path;
       * experimental source-only folding consumes exclusively the typed marker. */
      if (blk->len==1 && (source_only?blk->inst[0].op==CIR_SOURCE_UNREACHABLE:
          blk->inst[0].op==CIR_UNREACHABLE && !blk->inst[0].subop)) trap[b]=1;
    }
    for (int pass=0; pass<3; pass++) {
      bool prop=false;
      for (size_t b=0; b<f->len; b++) {
        if (trap[b]) continue;
        const CirBlock *blk=&f->blocks[b];
        if (blk->len==1 && blk->inst[0].op==CIR_JUMP &&
            blk->inst[0].yes>=1 && blk->inst[0].yes<=f->len &&
            trap[blk->inst[0].yes-1]) {
          trap[b]=1; prop=true;
        }
      }
      if (!prop) break;
    }
    for (size_t b=0; b<f->len; b++) {
      CirBlock *blk=&f->blocks[b];
      if (!blk->len) continue;
      CirInst *t=&blk->inst[blk->len-1];
      if (t->op!=CIR_BRANCH) continue;
      bool y=t->yes>=1 && t->yes<=f->len && trap[t->yes-1];
      bool n=t->no>=1 && t->no<=f->len && trap[t->no-1];
      if (y && !n) {
        t->op=CIR_JUMP; t->yes=t->no; t->no=0; t->a=0;
        if(source_only)f->early_source_assumes++;
      } else if (n && !y) {
        t->op=CIR_JUMP; t->no=0; t->a=0;
        if(source_only)f->early_source_assumes++;
      }
    }
    free(trap);
  }
}
void cir_optimize_unreachable_branches(CirModule *m){cir_optimize_unreachable_branches_policy(m,false);}
void cir_optimize_source_unreachable_branches(CirModule *m){cir_optimize_unreachable_branches_policy(m,true);}
void cir_add_data(CirModule *m, CirData data) {
  m->data=grow(m->data,&m->datacap,m->ndata,sizeof *m->data);
  m->data[m->ndata++]=data;
}
void cir_add_link(CirModule *m, CirLink link) {
  m->links=grow(m->links,&m->linkcap,m->nlinks,sizeof *m->links);
  m->links[m->nlinks++]=link;
}
/* Keep the authoring-order vector as the single source of truth. Unindexed
 * modules (including directly decoded full-CIR units) remain valid. Slots
 * carry one-based indices, not addresses invalidated on vector growth. */
static size_t visibility_slot(const CirModule *m,const char *name) {
  size_t mask=m->visibility_slots_cap-1u, h=(size_t)cir_name_hash(name)&mask;
  while(m->visibility_slots[h]&&strcmp(m->visibility[m->visibility_slots[h]-1u].name,name))
    h=(h+1u)&mask;
  return h;
}
static size_t visibility_find(const CirModule *m,const char *name) {
  if(m->visibility_slots_cap)return m->visibility_slots[visibility_slot(m,name)];
  for(size_t i=0;i<m->nvisibility;i++)if(!strcmp(m->visibility[i].name,name))return i+1u;
  return 0;
}
const CirVisibility *cir_symbol_visibility(const CirModule *m,const char *name) {
  size_t hit=visibility_find(m,name);
  return hit?&m->visibility[hit-1u]:NULL;
}
void cir_add_visibility(CirModule *m,CirVisibility attr,SrcLoc loc) {
  size_t found=visibility_find(m,attr.name);
  if(found){
    CirVisibility *v=&m->visibility[found-1u];
    if(v->visibility!=attr.visibility)
      fe_error(loc,"conflicting visibility for ELF symbol '%s'",attr.name);
    v->weak_undefined|=attr.weak_undefined;
    return;
  }
  m->visibility=grow(m->visibility,&m->visibilitycap,m->nvisibility,sizeof *m->visibility);
  m->visibility[m->nvisibility++]=attr;
  if(m->nvisibility<16)return;
  if(m->nvisibility>m->visibility_slots_cap/2u){
    size_t cap=32u;
    while(m->nvisibility>cap/2u){
      if(cap>SIZE_MAX/2u/sizeof(size_t))fe_error(loc,"CIR: visibility index too large");
      cap*=2u;
    }
    free(m->visibility_slots);
    m->visibility_slots=fe_alloc(cap*sizeof *m->visibility_slots);
    m->visibility_slots_cap=cap;
    for(size_t i=0;i<m->nvisibility;i++){
      size_t h=visibility_slot(m,m->visibility[i].name);
      if(!m->visibility_slots[h])m->visibility_slots[h]=i+1u;
    }
  }else{
    m->visibility_slots[visibility_slot(m,attr.name)]=m->nvisibility;
  }
}
static const char *const cir_op_names[]={
    "param","const","fconst","local","symbol","load","store","copy","cast",
    "add","sub","mul","div","mod","shl","shr","and","or","xor","neg","bnot",
    "eq","ne","lt","le","gt","ge","ptradd","call","jump","branch","return","unreachable","asm","bit_intrinsic","va_start","va_copy","va_end","va_arg",
    "stack_save","stack_restore","vla_alloc","atomic","tls_addr","overflow","label_mark","label_addr","indirect_jump","frame_address","return_address","alloca","switch",
    "vector_cmp","vector_movemask","vector_shr_bytes","x64_crc32","gnu_setjmp","gnu_longjmp","vector_bitwise","x64_bmi","vector_movntdq","x64_pause","source_unreachable","prefetch",
    "vector_lane","vector_splat","vector_mem","vector_blendv","select"};

/* CIR has dense, stable opcode IDs. Retain the entire accepted range without
   fetching an unrelated diagnostic string for every verified instruction. */
enum { CIR_OP_NAMES = sizeof cir_op_names / sizeof *cir_op_names };
_Static_assert(CIR_OP_NAMES == CIR_SELECT + 1, "CIR opcode names lost wire order");
static bool cir_op_known(CirOp op) {
  return (unsigned)op < CIR_OP_NAMES;
}
static const char *opname(CirOp op) {
  return cir_op_known(op) ? cir_op_names[op] : NULL;
}
static void check_value(const CirFn *f, CirId id, const CirInst *i) {
  if (!id || id >= f->next_id) fe_error(i->loc,"CIR: invalid value %u",id);
}
static void check_target(const CirFn *f, CirId id, const CirInst *i) {
  if (!id || id > f->len) fe_error(i->loc,"CIR: invalid branch target %u",id);
}
static bool ms_entry_cir_scalar(CirType t,bool result){
  if(t.kind==CIR_AGG&&result&&t.abi==CIR_ABI_SSE128&&t.size==16)return true;
  if(t.kind==CIR_VOID)return result;
  if(t.kind==CIR_PTR)return t.bits==64&&t.size==8;
  if(t.kind==CIR_FLOAT)return (t.bits==32&&t.size==4)||(t.bits==64&&t.size==8);
  if(t.kind!=CIR_INT)return false;
  if(t.flags&CIR_BOOL)return t.size==1;
  return t.bits==8*t.size&&(t.size==1||t.size==2||t.size==4||t.size==8);
}

void cir_verify_function(const CirFn *f) {
  if(f->ms_abi){
    if(f->variadic||f->nparams>64||!ms_entry_cir_scalar(f->result,true))
      fe_error(f->loc,"unsupported ms_abi function signature");
    for(size_t p=0;p<f->nparams;p++)if(!ms_entry_cir_scalar(f->params[p],false))
      fe_error(f->loc,"unsupported ms_abi parameter ABI");
  }
  if (!f->len) fe_error((SrcLoc){0},"CIR: missing entry block in %s",f->name);
  bool gnu_setjmp=false;
  for (size_t n=0;n<f->len;++n) {
    const CirBlock *b=&f->blocks[n];
    if (!b->len || !terminator(b->inst[b->len-1].op))
      fe_error((SrcLoc){0},"CIR: unterminated block %zu in %s",n+1,f->name);
    for (size_t k=0;k<b->len;++k) {
      const CirInst *i=&b->inst[k];
      if (!cir_op_known(i->op)) fe_error(i->loc,"CIR: invalid opcode");
      if(i->op==CIR_CALL&&(i->call_flags&CIR_CALL_MUSTTAIL)&&
         (k+2!=b->len||b->inst[k+1].op!=CIR_RETURN||b->inst[k+1].a!=i->id))
        fe_error(i->loc,"musttail call must lead directly to its matching return");
      if(i->op==CIR_SOURCE_UNREACHABLE&&(i->type.kind!=CIR_VOID||
         i->id||i->a||i->b||i->imm||i->hi||i->call_flags))
        fe_error(i->loc,"CIR: malformed source unreachable terminator");
      if(f->ms_abi&&(i->op==CIR_RETURN_ADDRESS||
                     (i->op==CIR_FRAME_ADDRESS&&i->imm)||
                     i->op==CIR_GNU_SETJMP||
                     (i->op==CIR_CALL&&cir_returns_twice(i))))
        fe_error(i->loc,"ms_abi definition does not support caller-frame, return-address or returns-twice introspection");
      if(i->op==CIR_GNU_SETJMP||i->op==CIR_GNU_LONGJMP){
        bool capture=i->op==CIR_GNU_SETJMP;
        gnu_setjmp|=capture;
        if(!i->a||i->b||i->imm||i->hi||
           cir_returns_twice(i)!=capture||
           (capture?(i->type.kind!=CIR_INT||i->type.bits!=32||k||n==0||
                     b->len!=2||b->inst[1].op!=CIR_JUMP):
                    (i->type.kind!=CIR_VOID||k+2!=b->len||
                     b->inst[k+1].op!=CIR_UNREACHABLE)))
          fe_error(i->loc,"CIR: malformed GNU non-local jump");
      }
      if(f->gnu_setjmp&&i->op==CIR_VLA_ALLOC)
        fe_error(i->loc,"GNU __builtin_setjmp is not supported in a function with a VLA");
      if(i->type.flags&CIR_SEG_MASK){
        CirType t=i->type;
        if((i->op!=CIR_LOAD&&i->op!=CIR_STORE) ||
           (t.flags&CIR_SEG_MASK)==CIR_SEG_MASK || (t.flags&CIR_ATOMIC) ||
           (t.kind!=CIR_INT&&t.kind!=CIR_PTR&&t.kind!=CIR_FLOAT) ||
           (t.size!=1&&t.size!=2&&t.size!=4&&t.size!=8) ||
           (t.kind==CIR_FLOAT&&t.size!=4&&t.size!=8) ||
           !i->a || (i->op==CIR_STORE&&!i->b))
          fe_error(i->loc,"CIR: malformed x86 named address space memory operation");
      }
      if (i->a) check_value(f,i->a,i);
      if (i->b) check_value(f,i->b,i);
      /* Common value and qualifier checks above apply to every instruction.
         Only the opcode's own structural checks can match from here on. */
      switch ((CirOp)i->op) {
      case CIR_VECTOR_CMP:
      case CIR_VECTOR_MOVEMASK:
      case CIR_VECTOR_SHR_BYTES:
      case CIR_VECTOR_BITWISE: {
        bool mask=i->op==CIR_VECTOR_MOVEMASK,cmp=i->op==CIR_VECTOR_CMP;
        bool bit=i->op==CIR_VECTOR_BITWISE;
        if(!i->a||!!i->b!=(cmp||bit)||
           (mask?(i->type.kind!=CIR_INT||i->type.bits!=32||i->imm):
                 (i->type.kind!=CIR_AGG||i->type.size!=16||i->imm>(bit?2:cmp?5:255))))
          fe_error(i->loc,"CIR: malformed native vector operation");
        break;
      }
      case CIR_VECTOR_MOVNTDQ:
        if (!i->a||!i->b||i->type.kind!=CIR_VOID||i->imm||i->hi)
          fe_error(i->loc,"CIR: malformed native non-temporal vector store");
        break;
      case CIR_VECTOR_LANE: {
        bool unary=i->imm==AIR_LANE_FSQRT;
        if(!i->id||!i->a||!!i->b==unary||i->type.kind!=CIR_AGG||
           (i->type.size!=16&&i->type.size!=32)||
           !air_simd_lane_rr_valid((unsigned)i->imm,i->type.size,i->hi,i->type.size))
          fe_error(i->loc,"CIR: malformed native register-SSA vector lane op");
        break;
      }
      case CIR_VECTOR_SPLAT: {
        if(!i->id||!i->a||i->b||i->hi||i->type.kind!=CIR_AGG||
           (i->type.size!=16&&i->type.size!=32)||
           (i->imm!=1&&i->imm!=2&&i->imm!=4&&i->imm!=8))
          fe_error(i->loc,"CIR: malformed native vector splat op");
        break;
      }
      case CIR_VECTOR_MEM: {
        bool load=i->id!=0;
        if(!i->a||i->imm>1||
           (load?(i->b||i->hi||i->type.kind!=CIR_AGG||(i->type.size!=16&&i->type.size!=32)):
                 (!i->b||i->type.kind!=CIR_VOID||(i->hi!=16&&i->hi!=32))))
          fe_error(i->loc,"CIR: malformed native vector memory op");
        break;
      }
      case CIR_VECTOR_BLENDV: {
        if(!i->id||!i->a||!i->b||!i->call||i->call->nargs!=1||!i->call->args[0]||
           i->type.kind!=CIR_AGG||i->type.size!=32||(i->subop!=4&&i->subop!=8))
          fe_error(i->loc,"CIR: malformed native vector blendv op");
        check_value(f,i->call->args[0],i);
        break;
      }
      case CIR_SELECT: {
        if(!i->id||!i->a||!i->b||!i->yes||i->subop>CIR_SELECT_COSTED||
           (i->subop==CIR_SELECT_COSTED&&i->type.kind!=CIR_INT)||
           (i->type.kind!=CIR_INT&&i->type.kind!=CIR_FLOAT&&i->type.kind!=CIR_PTR))
          fe_error(i->loc,"CIR: malformed select operation");
        check_value(f,i->yes,i);
        break;
      }
      case CIR_X64_CRC32:
        if (!(f->x64_isa&FE_X64_CRC32)||!i->a||!i->b||i->type.kind!=CIR_INT||
          !(i->type.flags&CIR_UNSIGNED)||i->type.bits!=(i->imm==8?64:32)||
          (i->imm!=1&&i->imm!=2&&i->imm!=4&&i->imm!=8))
          fe_error(i->loc,"CIR: malformed or unguarded x86 crc32 operation");
        break;
      case CIR_PREFETCH:
        if (i->type.kind!=CIR_VOID||i->id||!i->a||i->b||
                                i->imm>7||i->hi||i->call_flags)
          fe_error(i->loc,"CIR: malformed prefetch operation");
        break;
      case CIR_X64_PAUSE:
        if (i->type.kind!=CIR_VOID||i->id||i->a||i->b||
                               i->imm||i->hi||i->call_flags)
          fe_error(i->loc,"CIR: malformed x86 pause operation");
        break;
      case CIR_X64_BMI: {
        unsigned width=air_x64_bmi_width((unsigned)i->imm),op=air_x64_bmi_operation((unsigned)i->imm);
        bool unary=op==AIR_BMI_TZCNT;
        if(i->imm>255||op<AIR_BMI_TZCNT||op>AIR_BMI_PEXT||
           !(f->x64_isa&(op<=AIR_BMI_BEXTR?FE_X64_BMI:FE_X64_BMI2))||
           !i->a||!!i->b==unary||i->type.kind!=CIR_INT||!(i->type.flags&CIR_UNSIGNED)||
           i->type.bits!=width*8||(width!=4&&width!=8&&!(unary&&width==2)))
          fe_error(i->loc,"CIR: malformed or unguarded x86 bmi operation");
        break;
      }
      case CIR_PARAM:
        if (i->imm>=f->nparams)
          fe_error(i->loc,"CIR: invalid parameter");
        break;
      case CIR_JUMP:
        check_target(f,i->yes,i);
        break;
      case CIR_BRANCH:
        check_target(f,i->yes,i);
        check_value(f,i->a,i);
        check_target(f,i->no,i);
        break;
      case CIR_LABEL_MARK: {
        const char *sym=i->sym;
        if(k||i->id||i->type.kind!=CIR_VOID||!sym||strncmp(sym,".Lc23_label.",12)||
           sym[strspn(sym,".Lc23_label0123456789abcdef")])
          fe_error(i->loc,"CIR: malformed assembler label marker");
        break;
      }
      case CIR_LABEL_ADDR: {
        check_target(f,i->yes,i);
        if(i->type.kind!=CIR_PTR)fe_error(i->loc,"CIR: malformed label address");
        break;
      }
      case CIR_INDIRECT_JUMP:
        check_value(f,i->a,i);
        break;
      case CIR_SWITCH: {
        check_value(f,i->a,i);
        const CirSwitch *d=i->dispatch;
        if(!d||!d->cases||!d->count||i->b)
          fe_error(i->loc,"CIR: malformed switch");
        check_target(f,d->fallback,i);
        uint64_t prev=0;
        for(size_t n=0;n<d->count;n++){
          const CirSwitchCase *cs=d->cases+n;
          uint64_t start=cir_switch_order(cs->key);
          if(cs->span>UINT64_MAX-start||(n&&start<=prev))
            fe_error(i->loc,"CIR: unordered or overlapping switch cases");
          prev=start+cs->span;
          check_target(f,cs->target,i);
        }
        break;
      }
      case CIR_FRAME_ADDRESS:
      case CIR_RETURN_ADDRESS:
        if (i->type.kind!=CIR_PTR||i->a||i->b||i->imm>UINT_MAX)
          fe_error(i->loc,"CIR: malformed frame address operation");
        break;
      case CIR_RETURN:
        if ((i->a!=0)!=(f->result.kind!=CIR_VOID))
          fe_error(i->loc,"CIR: inconsistent return value");
        break;
      case CIR_BIT_INTRINSIC: {
        check_value(f,i->a,i);
        if(i->imm<FE_BIT_CTZ||i->imm>FE_BIT_BSR64||i->type.kind!=CIR_INT||i->b)
          fe_error(i->loc,"CIR: malformed bit intrinsic");
        break;
      }
      case CIR_VA_ARG: {
        check_value(f,i->a,i);
        if(i->type.kind!=CIR_PTR||!i->va_type||i->va_type->kind==CIR_VOID)
          fe_error(i->loc,"CIR: malformed va_arg");
        break;
      }
      case CIR_VA_START:
      case CIR_VA_COPY:
      case CIR_VA_END: {
        check_value(f,i->a,i);
        if(i->op==CIR_VA_COPY)check_value(f,i->b,i);
        if(i->op==CIR_VA_START&&!f->variadic)fe_error(i->loc,"va_start in non-variadic function");
        break;
      }
      case CIR_TLS_ADDR:
        if (!i->sym||i->type.kind!=CIR_PTR||i->a||i->b)
          fe_error(i->loc,"CIR: malformed TLS address");
        break;
      case CIR_STACK_SAVE:
        if (i->type.kind!=CIR_PTR||i->a||i->b)
          fe_error(i->loc,"CIR: malformed dynamic stack mark");
        break;
      case CIR_STACK_RESTORE:
        if (i->type.kind!=CIR_VOID||!i->a||i->b)
          fe_error(i->loc,"CIR: malformed dynamic stack restore");
        break;
      case CIR_VLA_ALLOC:
        if (i->type.kind!=CIR_PTR||!i->a||i->b||!i->hi||(i->hi&(i->hi-1))||i->hi>INT_MAX)
          fe_error(i->loc,"CIR: malformed variable local");
        break;
      case CIR_ALLOCA:
        if (i->type.kind!=CIR_PTR||!i->a||i->b||!f->has_alloca)
          fe_error(i->loc,"CIR: malformed function-lifetime stack allocation");
        break;
      case CIR_OVERFLOW: {
        const CirCall *oc=i->call;
        if(!i->a||!i->b||!oc||oc->nargs!=1||!oc->args||!oc->arg_types||
           oc->arg_types[0].kind!=CIR_INT||!oc->arg_types[0].bits||oc->arg_types[0].bits>128||
           !(i->type.flags&CIR_BOOL)||i->subop>C_OV_MUL)
          fe_error(i->loc,"CIR: malformed integer overflow operation");
        check_value(f,oc->args[0],i);
        break;
      }
      case CIR_ATOMIC_OP: {
        bool fence=i->imm==C_ATOMIC_THREAD_FENCE||i->imm==C_ATOMIC_SIGNAL_FENCE;
        if(i->imm>C_ATOMIC_SIGNAL_FENCE || (!!i->hi != (i->imm==C_ATOMIC_COMPARE)) ||
           (!fence&&!i->a) || (fence&&(i->type.kind!=CIR_VOID||i->a||i->b)) ||
           (!fence&&((i->imm==C_ATOMIC_LOAD)==!!i->b)))
          fe_error(i->loc,"CIR: malformed atomic operation");
        if(i->hi)check_value(f,(CirId)i->hi,i);
        break;
      }
      case CIR_ASM: {
        const CirAsm *a=i->asm_data;
        if (!a || !a->text || a->nops>30 || (a->nops && !a->ops) ||
            a->labels.len>30 || a->label_spellings.len!=a->labels.len)
          fe_error(i->loc,"CIR: malformed inline assembler");
        if(a->labels.len ? (!a->extended || !i->id || i->type.kind!=CIR_INT ||
                            i->type.bits!=32 || !(i->type.flags&CIR_UNSIGNED))
                         : (i->id || i->type.kind!=CIR_VOID))
          fe_error(i->loc,"CIR: malformed inline assembler successor selector");
        bool saw_input=false;
        for (size_t j=0;j<a->nops;j++) {
          const CirAsmOperand *op=a->ops+j;
          if (!op->constraint || !*op->constraint || (op->output && (saw_input || (!op->address&&!op->stack_pointer))))
            fe_error(i->loc,"CIR: invalid asm operand");
          saw_input|=!op->output;
          if(op->stack_pointer){
            if(op->type.bits!=64||op->address||op->value||op->integer_const||op->fixed_register||
               strcmp(op->constraint,op->output?"+r":"r"))
              fe_error(i->loc,"CIR: invalid architectural stack pointer operand");
            continue;
          }
          if (op->address) check_value(f,op->address,i);
          if (op->value) check_value(f,op->value,i);
          if(op->symbol&&(op->output||op->fixed_register||op->address||op->value||
             op->integer_const||strcmp(op->constraint,"i")))
            fe_error(i->loc,"CIR: malformed symbolic asm operand");
          if (!op->address && !op->value && !op->integer_const && !op->symbol)
            fe_error(i->loc,"CIR: asm operand has no value or address");
        }
        break;
      }
      case CIR_CALL: {
        size_t nargs=cir_nargs(i), nfixed=cir_nfixed(i);
        if(nfixed>nargs||(!cir_variadic(i)&&nfixed))
          fe_error(i->loc,"CIR: invalid fixed arguments on variadic call");
        if (!i->sym) check_value(f,i->a,i);
        for (size_t a=0;a<nargs;++a) check_value(f,i->call->args[a],i);
        break;
      }
      default: break;
      }
    }
  }
  if(gnu_setjmp!=f->gnu_setjmp)fe_error(f->loc,"CIR: inconsistent GNU setjmp metadata");
}
void cir_verify(const CirModule *m) {
  for(size_t j=0;j<m->nvisibility;j++){
    const CirVisibility *v=&m->visibility[j];
    if(!v->name||!*v->name||v->visibility<=FE_VIS_NONE||v->visibility>FE_VIS_PROTECTED)
      fe_error((SrcLoc){0},"CIR: malformed ELF symbol visibility");
  }
  for(size_t j=0;j<m->nlinks;j++){
    const CirLink *l=&m->links[j];
    if(!l->name||!*l->name||(l->internal&&l->weak)||
       (l->target?(!*l->target||!strcmp(l->name,l->target)):!l->weak))
      fe_error((SrcLoc){0},"CIR: malformed ELF linkage declaration");
  }
  for (size_t j=0;j<m->ndata;++j) {
    const CirData *d=&m->data[j];
    if (!d->name || !d->align || (d->align & (d->align-1)))
      fe_error((SrcLoc){0},"CIR: malformed global object");
    for (size_t n=0;n<d->nrelocs;++n) {
      const CirReloc *r=&d->relocs[n];
      if (!r->symbol || (r->width!=1 && r->width!=2 && r->width!=4 && r->width!=8) ||
          r->offset>d->size || r->width>d->size-r->offset)
        fe_error((SrcLoc){0},"CIR: malformed relocation in %s",d->name);
    }
  }
  for (size_t j=0;j<m->len;++j)
    cir_verify_function(m->fns[j]);
}
static void print_type(FILE *out,CirType t) {
  switch (t.kind) {
  case CIR_VOID: fputs("void",out); break;
  case CIR_INT: fprintf(out,"%c%u",t.flags&CIR_UNSIGNED?'u':'i',t.bits); break;
  case CIR_FLOAT: fprintf(out,"f%u",t.bits); break;
  case CIR_PTR: fprintf(out,"ptr%u",t.bits); break;
  case CIR_AGG: fprintf(out,"aggregate[%u,%u]",t.size,t.align); break;
  }
  if (t.flags&CIR_VOLATILE) fputs(" volatile",out);
  if (t.flags&CIR_ATOMIC) fputs(" atomic",out);
  if (t.flags&CIR_SEG_FS) fputs(" __seg_fs",out);
  if (t.flags&CIR_SEG_GS) fputs(" __seg_gs",out);
}
void cir_dump(FILE *out,const CirModule *m) {
  fputs("c23-cir 1\n",out);
  static const char *const visibility[]={NULL,"default","hidden","internal","protected"};
  for(size_t j=0;j<m->nvisibility;j++){
    const CirVisibility *v=&m->visibility[j];
    fprintf(out,"visibility @%s %s%s\n",v->name,visibility[v->visibility],
      v->weak_undefined?" weak_undefined":"");
  }
  for(size_t j=0;j<m->nlinks;j++){
    const CirLink *l=&m->links[j];
    if(l->target)fprintf(out,"%salias @%s = @%s\n",l->weak?"weak ":"",l->name,l->target);
    else fprintf(out,"weak_declare @%s\n",l->name);
  }
  for(size_t j=0;j<m->file_asm.len;j++)fprintf(out,"file_asm bytes=%zu\n",strlen(m->file_asm.data[j]));
  for (size_t j=0;j<m->ndata;++j) {
    const CirData *d=&m->data[j];
    if(d->section)fprintf(out,"# object section: %s\n",d->section);
    fprintf(out,"%sobject @%s size=%zu align=%zu relocations=%zu\n",d->weak?"weak ":"",d->name,d->size,d->align,d->nrelocs);
  }
  for (size_t j=0;j<m->len;++j) {
    const CirFn *f=m->fns[j];
    if(f->section)fprintf(out,"# function section: %s\n",f->section);
    fprintf(out,"%sfunction @%s(",f->weak?"weak ":"",f->name);
    for (size_t p=0;p<f->nparams;++p) {
      if (p) fputs(", ",out);
      print_type(out,f->params[p]);
    }
    if (f->variadic) fputs(f->nparams?", ...":"...",out);
    fputs(") -> ",out); print_type(out,f->result); fputs(" {\n",out);
    for (size_t n=0;n<f->len;++n) {
      const CirBlock *b=&f->blocks[n];
      fprintf(out,"bb%zu:\n",n+1);
      for (size_t k=0;k<b->len;++k) {
        const CirInst *i=&b->inst[k];
        fputs("  ",out);
        if (i->id) fprintf(out,"%%%u = ",i->id);
        fputs(opname(i->op),out);
        if (i->type.kind!=CIR_VOID) { fputc(' ',out); print_type(out,i->type); }
        if(i->op==CIR_VA_ARG){fputs(" of ",out);print_type(out,*i->va_type);}
        if (cir_symbol(i)) fprintf(out," @%s",cir_symbol(i));
        if (i->a) fprintf(out," %%%u",i->a);
        if (i->b) fprintf(out," %%%u",i->b);
        if(i->op==CIR_SWITCH){
          const CirSwitch *d=i->dispatch;
          fprintf(out," default=bb%u",d->fallback);
          for(size_t j=0;j<d->count;j++){
            const CirSwitchCase *cs=d->cases+j;
            fprintf(out," [0x%jx+0x%jx:bb%u]",(uintmax_t)cs->key,(uintmax_t)cs->span,cs->target);
          }
        }
        if (i->op==CIR_LOCAL)
          fprintf(out," bytes=%llu align=%llu",(unsigned long long)i->imm,(unsigned long long)i->hi);
        if (i->op==CIR_VLA_ALLOC) fprintf(out," align=%llu",(unsigned long long)i->hi);
        if (i->op==CIR_CONST || i->op==CIR_PARAM) {
          if (i->hi) fprintf(out," 0x%llx%016llx",(unsigned long long)i->hi,(unsigned long long)i->imm);
          else fprintf(out," 0x%llx",(unsigned long long)i->imm);
        }
        if (i->op==CIR_VA_START||i->op==CIR_VA_COPY||i->op==CIR_VA_END) {
          check_value(f,i->a,i);
          if(i->op==CIR_VA_COPY)check_value(f,i->b,i);
          if(i->op==CIR_VA_START&&!f->variadic)fe_error(i->loc,"va_start in non-variadic function");
        }
        if (i->op==CIR_ASM) {
          const CirAsm *a=i->asm_data;
          fprintf(out," %s operands=%zu",a->is_volatile?"volatile":"ordinary",a->nops);
          for (size_t j=0;j<a->nops;j++) {
            const CirAsmOperand *op=a->ops+j;
            fprintf(out," [%s",op->constraint);
            if(op->fixed_register)fprintf(out," register=%s",op->fixed_register);
            if(op->symbol)fprintf(out," symbol=@%s%+lld",op->symbol,(long long)op->addend);
            if (op->address) fprintf(out," addr=%%%u",op->address);
            if (op->value) fprintf(out," val=%%%u",op->value);
            if (op->integer_const) fprintf(out," imm=0x%llx",(unsigned long long)op->imm);
            fputc(']',out);
          }
        }
        if (i->op==CIR_BIT_INTRINSIC) {
          static const char *const names[]={NULL,"ctz","clz","popcount","bswap","ffs","parity","clrsb","bsr32","bsr64"};
          fprintf(out," %s",names[i->imm]);
        }
        if(i->op==CIR_X64_BMI)fprintf(out," mode=%llu",(unsigned long long)i->imm);
        if(i->op==CIR_X64_CRC32)fprintf(out," width=%llu",(unsigned long long)i->imm);
        if (i->op==CIR_ATOMIC_OP) fprintf(out," kind=%llu",(unsigned long long)i->imm);
        if (i->op==CIR_FCONST)
          fprintf(out," bits=0x%jx:0x%jx",(uintmax_t)i->hi,(uintmax_t)i->imm);
        if (i->op==CIR_FRAME_ADDRESS||i->op==CIR_RETURN_ADDRESS)fprintf(out," depth=%u",(unsigned)i->imm);
        for (size_t a=0;a<cir_nargs(i);++a) fprintf(out," %%%u",cir_arg(i,a));
        if (i->op==CIR_JUMP||i->op==CIR_BRANCH||i->op==CIR_LABEL_ADDR) {
          if (i->yes) fprintf(out," bb%u",i->yes);
          if (i->op==CIR_BRANCH && i->no) fprintf(out," bb%u",i->no);
          if (i->op==CIR_BRANCH && i->source_truth)
            fprintf(out," source-p=%u/1000",(unsigned)i->source_truth-1);
        }
        fputc('\n',out);
      }
    }
    fputs("}\n",out);
  }
}
