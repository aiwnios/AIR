/* In-process AIR cross-unit linker for a frontend-owned native final link.
 * This is not an object format or resolver for arbitrary/interposable inputs.
 * It never changes native definitions, globals, relocations or debug tables. */
#ifndef AIR_LINK_INDEX_H
#define AIR_LINK_INDEX_H

#include <stdlib.h>
#include <string.h>

#include "block_inline.h"
#include "sort.h"
#include "tier.h"

typedef enum { AIR_LINK_INDEXED=1, AIR_LINK_MERGED=2 } AirLinkMode;
enum {
  AIR_LINK_ABI_SYSV_WORD=1, AIR_LINK_I64=1, AIR_LINK_U64=2,
  AIR_LINK_NAME=96, AIR_LINK_MAX_DEFS=4096, AIR_LINK_MAX_BODIES=384,
  AIR_LINK_MAX_REFS=12, AIR_LINK_MAX_DEPTH=8,
};
#define AIR_LINK_NO_UNIT UINT32_MAX

typedef struct {
  uintptr_t symbol; /* Borrowed opaque identity, never dereferenced or serialized. */
  uint64_t offset;   /* Frontend-defined durable binding coordinate. */
} AirLinkBinding;
typedef struct {
  uint8_t abi, argc, result, arg[6];
} AirLinkSignature;
typedef struct {
  unsigned data_id;
  const char *name;
  AirLinkBinding binding; /* Zero only for a proven unresolved strong declaration. */
  AirLinkSignature sig;
} AirLinkRef;
typedef struct {
  uint32_t unit;
  const char *name;
  AirLinkBinding binding;
  AirLinkSignature sig;
  int strong; /* Noninterposable prevailing contract, not just exported visibility. */
  const AirFunction *body; /* Optional. No body means an opaque native definition. */
  const AirLinkRef *ref;
  unsigned nref;
} AirLinkDefinition;

enum {
  AIR_LINK_EFFECT_OPAQUE=1u, AIR_LINK_EFFECT_MEMORY=2u, AIR_LINK_EFFECT_CALL=4u,
  AIR_LINK_EFFECT_ADDRESS=8u, AIR_LINK_EFFECT_ASM=16u, AIR_LINK_EFFECT_VOLATILE=32u,
};
typedef struct {
  uint32_t id, unit;
  AirLinkBinding binding;
  AirLinkSignature sig;
  unsigned effects, importable;
} AirLinkResolved;
typedef struct {
  unsigned definitions, prevailing, native_only, retained_bodies, recipes,
           composed_defs, composed_edges, ambiguous;
} AirLinkStats;

/* Both modes have a compact same-scope recipe. Only merged mode may derive
 * it by resolving dependencies in independently retained AIR. The small
 * indexed recipe never owns AIR, backend pointers, or a reference graph. */
typedef struct {
  uint64_t imm;
  uint16_t op;
  uint8_t type, a, b, c, aux;
} AirLinkStep;
typedef struct {
  uint8_t n, argc, result;
  AirLinkStep step[AIR_INLINE_VALUES];
} AirLinkRecipe;
typedef struct {
  AirLinkRef ref;
  char name[AIR_LINK_NAME];
} AirLinkOwnedRef;
typedef struct {
  AirFunction f;
  unsigned nref;
  AirLinkOwnedRef ref[];
} AirLinkBody;
typedef struct {
  AirLinkResolved r;
  char name[AIR_LINK_NAME];
  AirLinkRecipe *recipe;
  AirLinkBody *body;
  unsigned strong, state;
} AirLinkRecord;
typedef struct { const char *name; uint32_t id; } AirLinkOrder;
typedef struct {
  AirLinkMode mode;
  AirLinkRecord *record;
  AirLinkOrder *order;
  unsigned n, cap, norder, sealed;
  AirLinkStats stats;
} AirLinkIndex;

static inline int air_link_name(const char *s) {
  if (!s || !*s) return 0;
  for (unsigned i=0; i<AIR_LINK_NAME; ++i) {
    unsigned c=(unsigned char)s[i];
    if (!c) return 1;
    if (!(c=='_' || (c>='a'&&c<='z') || (c>='A'&&c<='Z') || (i&&c>='0'&&c<='9')))
      return 0;
  }
  return 0;
}
static inline int air_link_word(unsigned raw) {
  return raw==AIR_LINK_I64 || raw==AIR_LINK_U64;
}
static inline int air_link_word_type(AirType t) { return t==AIR_I64 || t==AIR_U64; }
static inline int air_link_sig_valid(const AirLinkSignature *s) {
  if (!s || s->abi!=AIR_LINK_ABI_SYSV_WORD || !air_link_word(s->result) ||
      s->argc>sizeof s->arg) return 0;
  for (unsigned i=0; i<s->argc; ++i)
    if (!air_link_word(s->arg[i])) return 0;
  return 1;
}
static inline int air_link_sig_equal(const AirLinkSignature *a,const AirLinkSignature *b) {
  return air_link_sig_valid(a) && air_link_sig_valid(b) &&
         a->abi==b->abi && a->argc==b->argc && a->result==b->result &&
         !memcmp(a->arg,b->arg,a->argc);
}
static inline int air_link_binding_equal(AirLinkBinding a,AirLinkBinding b) {
  return a.symbol==b.symbol && a.offset==b.offset;
}

/* Source-level signedness needs the exact signature above. AIR may use a
 * signed carrier for an unsigned word, so here check the machine classes,
 * live operand and direct fixed-prototype form, not the carrier's spelling. */
static inline int air_link_call_matches(const AirFunction *f,unsigned block,
                                         unsigned at,const AirLinkSignature *sig) {
  if (!f || !f->v || !f->block || !f->calls || !air_link_sig_valid(sig) ||
      block>=f->nb || at>=f->nv || at<f->block[block].start || at>=f->block[block].end)
    return 0;
  const AirValue *v=&f->v[at];
  if (v->op!=AIR_CALL || !air_link_word_type(v->type) || v->aux<0 ||
      (unsigned)v->aux>=f->ncalls) return 0;
  const AirCall *c=&f->calls[v->aux];
  if (c->is_short!=1 || c->short_data_idx<0 || c->ret_f64 || c->sysv_ret_abi ||
      c->is_vararg || c->has_vargc_val || c->x64_ms_abi || c->x64_tls_gd ||
      c->is_self_tail || c->nargs!=sig->argc || c->arg_start>f->ncall_args ||
      c->nargs>f->ncall_args-c->arg_start || (c->nargs && !f->call_args)) return 0;
  for (unsigned i=0; i<c->nargs; ++i) {
    const AirCallArg *a=&f->call_args[c->arg_start+i];
    if (a->is_f64 || a->on_stack.size || a->val<f->block[block].start ||
        a->val>=at || !air_link_word_type(f->v[a->val].type)) return 0;
  }
  return 1;
}

static inline AirLinkIndex *air_link_new(AirLinkMode mode) {
  if (mode!=AIR_LINK_INDEXED && mode!=AIR_LINK_MERGED) return NULL;
  AirLinkIndex *x=calloc(1,sizeof *x);
  if (x) x->mode=mode;
  return x;
}
static inline void air_link_free(AirLinkIndex *x) {
  if (!x) return;
  for (unsigned i=0; i<x->n; ++i) {
    AirLinkRecord *r=&x->record[i];
    if (r->body) { air_function_free(&r->body->f); free(r->body); }
    free(r->recipe);
  }
  free(x->record); free(x->order); free(x);
}
static inline AirLinkStats air_link_stats(const AirLinkIndex *x) {
  return x ? x->stats : (AirLinkStats){0};
}

static inline unsigned air_link_effects(const AirFunction *f) {
  if (!f || !f->v || f->nv>AIR_MAX_VALUES) return AIR_LINK_EFFECT_OPAQUE;
  unsigned bits=f->nasms ? AIR_LINK_EFFECT_ASM : 0;
  if (f->has_setjmp || f->is_vararg || f->bc_fail_fn || f->npins) bits|=AIR_LINK_EFFECT_OPAQUE;
  for (unsigned i=0; i<f->nv; ++i) {
    const AirValue *v=&f->v[i];
    if (air_is_scalar_memory(v->op)) {
      if (v->a>=f->nv || f->v[v->a].op!=AIR_FRAME_ADDR) bits|=AIR_LINK_EFFECT_MEMORY;
      if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) bits|=AIR_LINK_EFFECT_VOLATILE;
    }
    switch (v->op) {
    case AIR_CALL: bits|=AIR_LINK_EFFECT_CALL; break;
    case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_LADDR:
    case AIR_SEG_LOAD: case AIR_X64_SEG_LOAD: case AIR_X64_SEG_STORE:
    case AIR_X64_ABS_ADDR32: bits|=AIR_LINK_EFFECT_ADDRESS; break;
    case AIR_RAW_ASM: bits|=AIR_LINK_EFFECT_ASM; break;
    case AIR_ATOMIC_RMW: case AIR_ATOMIC_CAS: case AIR_BITOP:
    case AIR_X64_ATOMIC_LOAD: case AIR_X64_ATOMIC_EXCHANGE:
      bits|=AIR_LINK_EFFECT_MEMORY|AIR_LINK_EFFECT_VOLATILE; break;
    default: break;
    }
  }
  return bits;
}

static inline int air_link_safe_body(const AirFunction *f,const AirLinkSignature *s) {
  if (!f || !f->v || !f->block || !air_link_sig_valid(s) || f->argc!=s->argc ||
      f->argc>AIR_INLINE_ARGS || !f->nb || f->nb>AIR_INLINE_BLOCKS ||
      !f->nv || f->nv>AIR_INLINE_SOURCE_VALUES || f->nvars>AIR_INLINE_SOURCE_VALUES ||
      f->ncalls>AIR_LINK_MAX_REFS || f->ncall_args>AIR_LINK_MAX_REFS*6 ||
      (f->nvars && !f->vars) || (f->ncalls && !f->calls) || (f->ncall_args && !f->call_args) ||
      f->nasms || f->npins || f->nswitches || f->nswitch_cases || f->extra_frame ||
      f->is_vararg || f->ret_f64 || f->sysv_ret_abi || f->param_stack ||
      f->has_setjmp || f->bc_fail_fn || f->x64_gnu_setjmp) return 0;
  for (unsigned i=0; i<f->argc; ++i)
    if (!f->param_f64 || f->param_f64[i]) return 0;
  if (!air_valid(f)) return 0;
  /* Splicing can leave call metadata unreachable, but its original value
   * IDs are still remapped while canonicalizing the combined body. */
  for (unsigned i=0; i<f->ncall_args; ++i)
    if (f->call_args[i].val>=f->nv) return 0;
  for (unsigned i=0; i<f->nv; ++i) {
    const AirValue *v=&f->v[i];
    if ((v->op!=AIR_NOP && v->type!=AIR_BOOL && !air_link_word_type(v->type)) ||
        air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) return 0;
    switch (v->op) {
    case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_FRAME_ADDR:
    case AIR_VGET: case AIR_VSET: case AIR_SHORT_ADDR: case AIR_CALL: break;
    case AIR_LOAD: case AIR_STORE:
      if (f->v[v->a].op!=AIR_FRAME_ADDR) return 0;
      break;
    default: if (!air_inline_pure(v)) return 0; break;
    }
  }
  return 1;
}

static inline AirLinkRecipe *air_link_make_recipe(const AirFunction *f,int composed) {
  AirInlineLeaf leaf;
  if (!(composed ? air_inline_extract_call_free(f,&leaf) : air_inline_extract(f,&leaf)) ||
      !air_link_word_type(leaf.value[leaf.result].type)) return NULL;
  AirLinkRecipe packed={.n=(uint8_t)leaf.n,.argc=(uint8_t)leaf.argc,.result=(uint8_t)leaf.result};
  for (unsigned i=0; i<leaf.n; ++i) {
    const AirValue *v=&leaf.value[i];
    int n=air_mode_arity(v->op, v->aux);
    if ((!air_link_word_type(v->type) && v->type!=AIR_BOOL) ||
        (v->op!=AIR_ARG && !air_inline_pure(v)) || (unsigned)v->op>UINT8_MAX ||
        n<0 || n>3 || (n>0 && v->a>=i) || (n>1 && v->b>=i) || (n>2 && v->c>=i) ||
        (v->op==AIR_ARG && (!air_link_word_type(v->type) || v->imm>=leaf.argc))) return NULL;
    AirLinkStep *p=&packed.step[i];
    *p=(AirLinkStep){.op=(uint8_t)v->op,.type=(uint8_t)v->type,
      .a=n>0?(uint8_t)v->a:0,.b=n>1?(uint8_t)v->b:0,.c=n>2?(uint8_t)v->c:0};
    if (v->op==AIR_ARG || v->op==AIR_IMM) p->imm=v->imm;
    if (v->op==AIR_ICMP || v->op==AIR_SEXT || v->op==AIR_ZEXT) p->aux=(uint8_t)v->aux;
  }
  AirLinkRecipe *r=malloc(sizeof *r);
  if (r) *r=packed;
  return r;
}
static inline void air_link_unpack(const AirLinkRecipe *r,AirInlineLeaf *leaf) {
  *leaf=(AirInlineLeaf){.n=r->n,.argc=r->argc,.result=r->result};
  for (unsigned i=0; i<r->n; ++i) {
    AirLinkStep x=r->step[i];
    leaf->value[i]=(AirValue){.op=x.op,.type=x.type,.a=x.a,.b=x.b,.c=x.c,
                             .imm=x.imm,.aux=x.aux};
  }
}

static inline const AirLinkRef *air_link_ref_for(const AirLinkBody *b,unsigned id) {
  for (unsigned i=0; i<b->nref; ++i)
    if (b->ref[i].ref.data_id==id) return &b->ref[i].ref;
  return NULL;
}
static inline AirLinkBody *air_link_capture(const AirLinkDefinition *d) {
  if (d->nref>AIR_LINK_MAX_REFS || (d->nref && !d->ref)) return NULL;
  for (unsigned i=0; i<d->nref; ++i) {
    if (!air_link_name(d->ref[i].name) || !air_link_sig_valid(&d->ref[i].sig) ||
        (!d->ref[i].binding.symbol && d->ref[i].binding.offset)) return NULL;
    for (unsigned j=0; j<i; ++j)
      if (d->ref[i].data_id==d->ref[j].data_id) return NULL;
  }
  AirLinkBody *b=calloc(1,sizeof *b+d->nref*sizeof *b->ref);
  if (!b) return NULL;
  if (!air_function_clone(d->body,&b->f)) { free(b); return NULL; }
  b->nref=d->nref;
  for (unsigned i=0; i<b->nref; ++i) {
    b->ref[i].ref=d->ref[i];
    strcpy(b->ref[i].name,d->ref[i].name);
    b->ref[i].ref.name=b->ref[i].name;
  }
  return b;
}

/* Returns a deterministic insertion ID; multiple historical definitions
 * may share a spelling. Declining a body is not declining its native
 * symbol. Reserve zero for no record / allocation or input failure. */
static inline uint32_t air_link_add(AirLinkIndex *x,const AirLinkDefinition *d) {
  if (!x || x->sealed || !d || !air_link_name(d->name) ||
      d->unit==AIR_LINK_NO_UNIT || !d->binding.symbol || x->n==AIR_LINK_MAX_DEFS) return 0;
  if (x->n==x->cap) {
    unsigned cap=x->cap ? x->cap*2 : 32;
    if (cap>AIR_LINK_MAX_DEFS) cap=AIR_LINK_MAX_DEFS;
    AirLinkRecord *records=realloc(x->record,cap*sizeof *records);
    if (!records) return 0;
    x->record=records; x->cap=cap;
  }
  AirLinkRecord *r=&x->record[x->n++];
  *r=(AirLinkRecord){.r={.id=x->n,.unit=d->unit,.binding=d->binding,.sig=d->sig,
                         .effects=air_link_effects(d->body)},.strong=!!d->strong};
  strcpy(r->name,d->name);
  if (r->strong && air_link_safe_body(d->body,&d->sig)) {
    if (x->mode==AIR_LINK_INDEXED)
      r->recipe=air_link_make_recipe(d->body,0);
    else if (x->stats.retained_bodies<AIR_LINK_MAX_BODIES) {
      r->body=air_link_capture(d);
      if (r->body) ++x->stats.retained_bodies;
    }
  }
  x->stats.definitions=x->n;
  return r->r.id;
}

static inline int air_link_order_cmp(const void *p,const void *q) {
  const AirLinkOrder *a=p,*b=q;
  int by_name=strcmp(a->name,b->name);
  return by_name ? by_name : (a->id>b->id)-(a->id<b->id);
}
/* Name then id is a total order (ids are unique), so the generated stable
 * sort produces exactly the qsort order. */
static inline int air_link_order_less(AirLinkOrder a,AirLinkOrder b) {
  int by_name=strcmp(a.name,b.name);
  return by_name ? by_name<0 : a.id<b.id;
}
AIR_DEFINE_SORT(air_link_order_sort,AirLinkOrder,air_link_order_less)
static inline uint32_t air_link_id(const AirLinkIndex *x,const char *name) {
  if (!x || !x->sealed || !air_link_name(name)) return 0;
  unsigned lo=0, hi=x->norder;
  while (lo<hi) {
    unsigned mid=lo+(hi-lo)/2;
    if (strcmp(x->order[mid].name,name)<0) lo=mid+1; else hi=mid;
  }
  return lo<x->norder && !strcmp(x->order[lo].name,name) ? x->order[lo].id : 0;
}
static inline int air_link_find(const AirLinkIndex *x,const char *name,AirLinkResolved *out) {
  uint32_t id=air_link_id(x,name);
  if (!out || !id) return 0;
  *out=x->record[id-1].r;
  return 1;
}
static inline uint32_t air_link_resolve(const AirLinkIndex *x,const AirLinkRef *ref) {
  uint32_t id=ref ? air_link_id(x,ref->name) : 0;
  if (!id) return 0;
  const AirLinkResolved *r=&x->record[id-1].r;
  if (!air_link_sig_equal(&r->sig,&ref->sig)) return 0;
  if (ref->binding.symbol ? !air_link_binding_equal(r->binding,ref->binding) :
                            ref->binding.offset!=0) return 0;
  return id;
}

/* A merged job sees verified owned AIR across the final graph. Reify
 * native calls in a scratch clone only where every reachable edge has a
 * proved typed recipe; never discard an effectful/opaque call or recurse
 * into a cycle. The owned originals remain immutable. */
/* Flatten only block-local copies and repeated integer immediates after
 * all calls were replaced. This recovers the small leaf budget without
 * extending live ranges across blocks or changing effect ordering. */
static inline void air_link_shrink_body(AirFunction *f) {
  unsigned representative[AIR_INLINE_SOURCE_VALUES];
  for (unsigned i=0; i<f->nv; ++i) representative[i]=i;
  for (unsigned k=0; k<f->nb; ++k) {
    AirBlock *b=&f->block[k];
    for (unsigned i=b->start; i<b->end; ++i) {
      AirValue *v=&f->v[i];
      int n=air_mode_arity(v->op, v->aux);
      if (n>0) v->a=representative[v->a];
      if (n>1) v->b=representative[v->b];
      if (n>2) v->c=representative[v->c];
      if (v->op==AIR_COPY && v->type==f->v[v->a].type) {
        representative[i]=v->a;
      } else if (v->op==AIR_IMM) {
        for (unsigned j=b->start; j<i; ++j)
          if (f->v[j].op==AIR_IMM && f->v[j].type==v->type && f->v[j].imm==v->imm) {
            representative[i]=j;
            break;
          }
      }
      if (representative[i]!=i) v->op=AIR_NOP;
    }
    if (air_exit_has_value(b->exit)) b->result=representative[b->result];
  }
  for (unsigned i=0; i<f->ncall_args; ++i)
    f->call_args[i].val=representative[f->call_args[i].val];
}

static inline AirLinkRecipe *air_link_compose(AirLinkIndex *x,uint32_t id,unsigned depth) {
  AirLinkRecord *r=&x->record[id-1];
  if (r->recipe) return r->recipe;
  if (!r->body || r->state || depth>=AIR_LINK_MAX_DEPTH) return NULL;
  r->state=1;
  r->recipe=air_link_make_recipe(&r->body->f,r->body->f.ncalls!=0);
  if (r->recipe) { r->state=2; return r->recipe; }
  AirFunction f={0};
  unsigned edits=0;
  int ok=air_function_clone(&r->body->f,&f);
  AirBlockStore bs;
  int bs_init=0;
  if (ok && !air_valid(&f)) ok=0;
  for (unsigned k=f.nb; ok && k--;) {
    unsigned blen=f.block[k].end-f.block[k].start;
    for (unsigned pos=blen; ok && pos--;) {
      unsigned at=f.block[k].start+pos;
      const AirValue *v=&f.v[at];
      if (v->op!=AIR_CALL) continue;
      const AirCall *c=&f.calls[v->aux];
      const AirLinkRef *ref=air_link_ref_for(r->body,(unsigned)c->short_data_idx);
      uint32_t target=air_link_resolve(x,ref);
      if (!target || target==id || !air_link_call_matches(&f,k,at,&ref->sig)) { ok=0; break; }
      AirLinkRecipe *dep=air_link_compose(x,target,depth+1);
      unsigned cur_nv=bs_init?bs.nv:f.nv;
      if (!dep || cur_nv>(unsigned)AIR_INLINE_SOURCE_VALUES-dep->n) { ok=0; break; }
      AirInlineLeaf leaf;
      air_link_unpack(dep,&leaf);
      if (!bs_init) {
        if (!air_bstore_from_fn(&bs,&f)) { ok=0; break; }
        bs_init=1;
      }
      if (!air_inline_splice_bs(&bs,&f,k,pos,&leaf,AIR_INLINE_SOURCE_VALUES)) {
        ok=0; break;
      }
      ++edits;
    }
  }
  if (bs_init) {
    if (ok && edits) ok=air_bstore_commit_to_fn(&bs,&f);
    air_bstore_free(&bs);
  }
  if (ok && edits) {
    air_link_shrink_body(&f);
    r->recipe=air_link_make_recipe(&f,1);
  }
  air_function_free(&f);
  if (r->recipe) {
    ++x->stats.composed_defs;
    x->stats.composed_edges+=edits;
  }
  r->state=2;
  return r->recipe;
}

/* Final symbol validation is the frontend's authoritative prevailing test.
 * Stale history is invisible, and conflicting accepted definitions mark
 * only that name ambiguous instead of preventing unrelated native use. */
static inline int air_link_seal(AirLinkIndex *x,
              int (*prevails)(void *,const char *,AirLinkBinding,const AirLinkSignature *),
              void *context) {
  if (!x || x->sealed || !prevails) return 0;
  if (x->n && !(x->order=malloc(x->n*sizeof *x->order))) return 0;
  unsigned used=0;
  for (unsigned i=0; i<x->n; ++i) {
    AirLinkRecord *r=&x->record[i];
    if (r->strong && prevails(context,r->name,r->r.binding,&r->r.sig))
      x->order[used++]=(AirLinkOrder){r->name,r->r.id};
  }
  if (used>1) air_link_order_sort(x->order,used);
  for (unsigned i=0; i<used;) {
    unsigned j=i+1;
    while (j<used && !strcmp(x->order[j].name,x->order[i].name)) ++j;
    AirLinkOrder selected=x->order[i];
    if (j-i>1) { selected.id=0; ++x->stats.ambiguous; }
    else ++x->stats.prevailing;
    x->order[x->norder++]=selected;
    i=j;
  }
  x->sealed=1;
  for (unsigned i=0; i<x->norder; ++i) {
    uint32_t id=x->order[i].id;
    if (!id) continue;
    AirLinkRecord *r=&x->record[id-1];
    if (x->mode==AIR_LINK_MERGED) air_link_compose(x,id,0);
    if (r->recipe) { r->r.importable=1; ++x->stats.recipes; }
    else ++x->stats.native_only;
  }
  return 1;
}

static inline int air_link_import(const AirLinkIndex *x,uint32_t caller_unit,
                                   const AirLinkRef *ref,AirInlineLeaf *out,
                                   uint32_t *definition_id) {
  uint32_t id=air_link_resolve(x,ref);
  if (!id || !out || caller_unit==AIR_LINK_NO_UNIT) return 0;
  const AirLinkRecord *r=&x->record[id-1];
  if (!r->recipe || (x->mode==AIR_LINK_INDEXED && caller_unit==r->r.unit)) return 0;
  air_link_unpack(r->recipe,out);
  if (definition_id) *definition_id=id;
  return 1;
}

#endif
