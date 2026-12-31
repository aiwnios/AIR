/* Original translation-unit and statement parser for the AIR C frontend. */
#include "asm_air.h"
#include "../posit_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#if FE_HOST_ASAN
#  include <sanitizer/asan_interface.h>
#endif

enum {
  SMALL_BINDINGS = 4, BUCKETS = 64, SCOPE_BLOOM_WORDS = 2
};
typedef struct Binding Binding;
struct Binding {
  const char *name;
  Var *var;
  union {
    Type *tag, *declaration_type;
  };
  Binding *next;
  uint32_t hash;
};
typedef struct {
  Binding *small[SMALL_BINDINGS], **ordered, **expanded;
  size_t count, capacity;
  /* Array of 32-bit Bloom filters over bindings in this scope so inner-block
   * misses during lexical lookup skip table/array probes in one check. */
  uint32_t bloom[SCOPE_BLOOM_WORDS];
} Bindings;
static inline uint32_t bloom32_mask(uint32_t h) {
  return (UINT32_C(1) << (h & 31u)) | (UINT32_C(1) << ((h >> 16) & 31u));
}
static inline unsigned bloom32_word(uint32_t h, unsigned words_mask) {
  return (h >> 5) & words_mask;
}
typedef struct VM VM;
struct VM {
  VM *previous;
};
typedef struct ExprScope ExprScope;
struct ExprScope {
  ExprScope *previous;
};
typedef struct Jump Jump;
struct Jump {
  VM *origin;
  ExprScope *expr;
  SrcLoc loc;
  Jump *next;
};
typedef struct Label Label;
struct Label {
  const char *name, *key;
  SrcLoc loc;
  bool defined, addressed, local, named_used;
  VM *target;
  ExprScope *expr;
  Jump *uses;
  Stmt *definition;
  Label *next, *scope_next;
  FeAttrs *attrs;
};
typedef struct NamedControl NamedControl;
struct NamedControl {
  Label *label;
  Stmt *target;
  NamedControl *outer;
};
typedef unsigned __int128 CaseWord;
typedef struct Case Case;
/* Accepted case ranges stay sorted and pairwise disjoint; overlap tests are a
   binary search instead of a scan of every earlier case. */
struct Case {
  CaseWord low, high;
};
typedef struct Switch Switch;
struct Switch {
  Type *control;
  Case *cases;
  unsigned ncases, casecap;
  unsigned domain_bits;
  bool domain_uns, has_default, has_fallthrough;
  Switch *outer;
  VM *origin;
  ExprScope *expr;
};
typedef struct InlineStorage InlineStorage;
typedef struct UnusedConst UnusedConst;
struct UnusedConst {
  Var *var;
  SrcLoc loc;
  UnusedConst *next;
};
enum { UNUSED_CONST_RECORDED = 1u << 8 };
enum { BINDING_BLOCK_N = 256 };
typedef struct BindingBlock {
  struct BindingBlock *next;
  Binding nodes[BINDING_BLOCK_N];
} BindingBlock;
enum {
  TYPEDEF_FILTER_WORDS = 32, INDEX_CLASSES = sizeof (size_t)*CHAR_BIT
};
typedef struct ParseBlock {
  struct ParseBlock *next;
  size_t used, capacity;
  max_align_t data[];
} ParseBlock;
/* Bucket vectors are recycled by size class when a lexical scope is left,
 * rather than retaining every previous scope's capacity until TU exit. */
typedef struct IndexBlock {
  struct IndexBlock *next;
  size_t capacity;
  Binding *slots[];
} IndexBlock;
typedef struct {
  Bindings linkage;
  BindingBlock *binding_blocks;
  unsigned binding_used;
  ParseBlock *parse_blocks;
  IndexBlock *index_free[INDEX_CLASSES];
  Scope *free_scopes;
  InlineStorage *inline_storage;
  UnusedConst *unused_consts;
  unsigned loop_depth, unique;
  Label *labels;
  Jump *indirect;
  Switch *sw;
  NamedControl *named;
  ExprScope *stmt_expr;
  Var **global_tail;
  /* Monotonic array of 32-bit blocked Bloom filters for every typedef name
   * declared in this TU. Lets p_is_type() reject non-typedef identifiers
   * without walking lexical scopes; false positives fall through to exact
   * lookup so local variable shadowing remains exact. */
  uint32_t typedef_filter[TYPEDEF_FILTER_WORDS];
} Context;
struct Scope {
  Scope *parent;
  Bindings names, tags;
  Context *ctx;
  VM *vm;
  Label *labels;
  Var *pending_auto;
  bool function_entry;
};

/* Parser-only state does not escape p_parse: the AST refers to declarations
 * and types independently of lexical binding, VM and label bookkeeping.
 * Stable chunks release as a unit once all diagnostics have consumed it. */
static void *parse_alloc(Context *ctx,size_t bytes) {
  const size_t align = _Alignof (max_align_t);
  if (!bytes)bytes = 1;
  if (bytes>SIZE_MAX-(align-1))fe_error((SrcLoc){0},"parser arena overflow");
  size_t need = (bytes+align-1)&~(align-1);
#if FE_HOST_ASAN
  if (need>SIZE_MAX-align)fe_error((SrcLoc){0},"parser arena overflow");
  need += align;
#endif
  ParseBlock *b = ctx->parse_blocks;
  if (!b||need>b->capacity-b->used) {
    size_t cap = need < 65536 ? 65536 : need;
    if (cap>SIZE_MAX-sizeof *b)fe_error((SrcLoc){0},"parser arena overflow");
    b = calloc(1,sizeof *b+cap);
    if (!b)fe_error((SrcLoc){0},"out of memory");
    b->capacity = cap;
    b->next = ctx->parse_blocks;
    ctx->parse_blocks = b;
#if FE_HOST_ASAN
    __asan_poison_memory_region(b->data,cap);
#endif
  }
  void *out = (char *)b->data+b->used;
  b->used += need;
#if FE_HOST_ASAN
  __asan_unpoison_memory_region(out,bytes);
#endif
  return out;
}
static void parse_dispose(Context *ctx) {
  while (ctx->parse_blocks) {
    ParseBlock *b = ctx->parse_blocks;
    ctx->parse_blocks = b->next;
    free(b);
  }
}
static unsigned index_class(size_t n) {
  unsigned k = 0;
  while (n>1) {
    n >>= 1;
    ++k;
  }
  return k;
}
static Binding **index_alloc(Context *ctx,size_t capacity) {
  unsigned k = index_class(capacity);
  IndexBlock *b = ctx->index_free[k];
  if (b) {
    ctx->index_free[k] = b->next;
#if FE_HOST_ASAN
    __asan_unpoison_memory_region(b->slots,capacity*sizeof *b->slots);
#endif
    memset(b->slots,0,capacity*sizeof *b->slots);
  } else {
    if (capacity>(SIZE_MAX-sizeof *b)/sizeof *b->slots)
    fe_error((SrcLoc){0},"too many declarations in one namespace");
    b = parse_alloc(ctx,sizeof *b+capacity*sizeof *b->slots);
    b->capacity = capacity;
  }
  return b->slots;
}
static void index_release(Context *ctx,Binding **slots) {
  if (!slots)return;
  IndexBlock *b = (IndexBlock *)((char *)slots - offsetof(IndexBlock,slots));
  unsigned k = index_class(b->capacity);
#if FE_HOST_ASAN
  __asan_poison_memory_region(slots,b->capacity*sizeof *slots);
#endif
  b->next = ctx->index_free[k];
  ctx->index_free[k] = b;
}

Tok p_next(Parser *p) {
  Tok t = p_peek(p);
  if (p->pos<p->len) ++p->pos;
  if (t.kind==T_X64_TARGET_PRAGMA)fe_error(t.loc,"#pragma GCC target option must be between file-scope declarations");
  return t;
}
Tok p_expect(Parser *p,const char *s) {
  Tok t = p_next(p);
  if (!fe_eq(t,s)) fe_error(t.loc,"expected '%s', got '%s'",s,t.text);
  return t;
}

static unsigned binding_bucket(const Binding *b) {
  return b->hash&(BUCKETS-1);
}
static Binding *first_binding(const Bindings *table,unsigned bucket) {
  if (table->ordered)return table->ordered[bucket];
  for (size_t i=0;i<table->count;i++) {
    Binding *b = table->small[i];
    unsigned current = binding_bucket(b);
    if (current==bucket)return b;
    if (current>bucket)break;
  }
  return NULL;
}
static Binding *find_hashed(const Bindings *table,const char *s,uint32_t h) {
  /* Large namespaces use a flat open-addressed table (no linked-list pointer
   * chasing); interned spellings short-circuit on pointer identity. */
  if (table->expanded) {
    size_t mask = table->capacity-1, idx = (size_t)h&mask;
    for (;;) {
      Binding *b = table->expanded[idx];
      if (!b)return NULL;
      if (b->name==s||(b->hash==h&&!strcmp(b->name,s)))return b;
      idx = (idx+1)&mask;
    }
  } else if (table->ordered) {
    for (Binding *b=table->ordered[h&(BUCKETS-1)];b;b=b->next)
    if (b->name==s||(b->hash==h&&!strcmp(b->name,s)))return b;
  } else {
    for (size_t i=0;i<table->count;i++) {
      Binding *b = table->small[i];
      if (b->name==s||(b->hash==h&&!strcmp(b->name,s)))return b;
    }
  }
  return NULL;
}
static Binding *find(const Bindings *table,const char *s) {
  return table->count ? find_hashed(table,s,fe_name_hash(s)) : NULL;
}
static void grow_bindings(Context *ctx,Bindings *table) {
  if (table->capacity>SIZE_MAX/2/sizeof(Binding *))
  fe_error((SrcLoc){0},"too many declarations in one namespace");
  size_t capacity = table->capacity ? table->capacity*2 : BUCKETS*8;
  Binding **expanded = index_alloc(ctx,capacity);
  size_t mask = capacity-1;
  /* Keep the original bucket chains for identical warning iteration order,
     while lookups use a flat linear-probed open-addressed array. */
  for (unsigned i=0;i<BUCKETS;i++)for (Binding *b=table->ordered[i];b;b=b->next) {
    size_t idx = (size_t)b->hash&mask;
    while (expanded[idx])idx = (idx+1)&mask;
    expanded[idx] = b;
  }
  index_release(ctx,table->expanded);
  table->expanded = expanded;
  table->capacity = capacity;
}
static void promote_bindings(Context *ctx,Bindings *table) {
  table->ordered = index_alloc(ctx,BUCKETS);
  /* Visit in reverse so a bucket head is the newest binding in that bucket.
     The within-bucket links and individual binding addresses are unchanged. */
  for (size_t i=table->count;i>0;i--) {
    Binding *b = table->small[i-1];
    table->ordered[binding_bucket(b)] = b;
  }
}
static void free_binding_indexes(Context *ctx,Bindings *table) {
  index_release(ctx,table->ordered);
  index_release(ctx,table->expanded);
}
static Binding *new_binding(Context *ctx) {
  if (!ctx->binding_blocks||ctx->binding_used==BINDING_BLOCK_N) {
    BindingBlock *block = parse_alloc(ctx,sizeof *block);
    block->next = ctx->binding_blocks;
    ctx->binding_blocks = block;
    ctx->binding_used = 0;
  }
  return &ctx->binding_blocks->nodes[ctx->binding_used++];
}
/* The caller already checked this namespace with the same spelling hash. */
static Binding *insert_binding(Context *ctx,Bindings *table,const char *name,uint32_t h) {
  if (!table->ordered&&table->count==SMALL_BINDINGS)promote_bindings(ctx,table);
  if (table->expanded ? (table->count*10>=table->capacity*6) : (table->count>=BUCKETS*2))grow_bindings(ctx,table);
  unsigned i = h&(BUCKETS-1);
  Binding *b = new_binding(ctx);
  b->name = name;
  b->hash = h;
  if (table->ordered) {
    b->next = table->ordered[i];
    table->ordered[i] = b;
  } else {
    /* Match the diagnostic walk: ascending bucket, newest within bucket. */
    size_t at = 0;
    while (at<table->count&&binding_bucket(table->small[at])<i)at++;
    if (at<table->count&&binding_bucket(table->small[at])==i)b->next =
        table->small[at];
    for (size_t j=table->count;j>at;j--)table->small[j] = table->small[j-1];
    table->small[at] = b;
  }
  table->count++;
  table->bloom[bloom32_word(h, SCOPE_BLOOM_WORDS - 1)] |= bloom32_mask(h);
  if (table->expanded) {
    size_t mask = table->capacity-1, idx = (size_t)h&mask;
    while (table->expanded[idx])idx = (idx+1)&mask;
    table->expanded[idx] = b;
  }
  return b;
}
static Scope *root(Parser *p) {
  Scope *s = p->scope;
  while (s->parent) s = s->parent;
  return s;
}
static Binding *bind(Context *ctx,Bindings *table,const char *name) {
  uint32_t h = fe_name_hash(name);
  Binding *b = find_hashed(table,name,h);
  return b ? b : insert_binding(ctx,table,name,h);
}
void p_enter(Parser *p) {
  Context *ctx = p->scope ? p->scope->ctx : fe_alloc(sizeof(Context));
  Scope *s = ctx->free_scopes;
  if (s) {
    ctx->free_scopes = s->parent;
    memset(s,0,sizeof *s);
  }
  else s = parse_alloc(ctx,sizeof(*s));
  s->parent = p->scope;
  s->ctx = ctx;
  if (!s->parent) ctx->global_tail = &p->globals;
  else s->vm = s->parent->vm;
  p->scope = s;
}
bool p_file_scope(Parser *p) {
  return p->scope && !p->scope->parent;
}
static void warn_unused_binding(Parser *p,Binding *b) {
  Var *v = b->var;
  const FeAttrs *va = fe_var_attrs(v);
  if (v->unused_check && v->unused_check!=UNUSED_CONST_RECORDED && !v->referenced &&
     !(va && va->maybe_unused) && fe_attr_enabled(p->options,v->unused_check))
  fe_warn(v->loc,"unused %s '%s'",v->unused_check==FE_UNUSED_PARAMETER?"parameter":"variable",b->name);
}
/* File-scope read-only objects have their own GCC diagnostic. Level 1
   uses the logical filename, as GCC does for #line and GNU linemarkers;
   level 2 includes user headers but leaves system headers alone. */
static void record_unused_const(Parser *p,Var *v,Type *t,Tok site) {
  while (t->kind==TY_ARRAY)t = t->base;
  int level = fe_unused_const_level(p->options);
  const char *main = p->options ? p->options->diagnostic_main_file : NULL;
  bool warn = level && !t->is_volatile && !site.system_header &&
  (level == 2 || !main || !strcmp(site.loc.path,main));
  if (v->unused_check==UNUSED_CONST_RECORDED) {
    /* The latest declaration represents a tentative definition until a
       real initializer fixes its source location. */
    for (UnusedConst *a=p->scope->ctx->unused_consts;a;a=a->next)if (a->var==v) {
      a->loc = warn ? site.loc : (SrcLoc){0};
      break;
    }
  } else if (warn) {
    UnusedConst *a = parse_alloc(p->scope->ctx,sizeof(*a));
    *a = (UnusedConst){v, site.loc, p->scope->ctx->unused_consts};
    p->scope->ctx->unused_consts = a;
    v->unused_check = UNUSED_CONST_RECORDED;
  }
}
static bool file_const_type(Type *t) {
  for (;t->kind==TY_ARRAY;t=t->base)if (t->is_const)return true;
  return t->is_const;
}
void p_leave(Parser *p) {
  Scope *leaving = p->scope;
  Bindings *names = &leaving->names;
  if (fe_attr_enabled(p->options,FE_UNUSED_VARIABLE|FE_UNUSED_PARAMETER)) {
    if (names->ordered) {
      for (unsigned i=0;i<BUCKETS;i++)for (Binding *b=names->ordered[i];b;b=b->next)
      warn_unused_binding(p,b);
    } else {
      for (size_t i=0;i<names->count;i++)warn_unused_binding(p,names->small[i]);
    }
  }
  /* The AST references declarations and types independently of the scope. */
  p->scope = leaving->parent;
  free_binding_indexes(leaving->ctx,names);
  free_binding_indexes(leaving->ctx,&leaving->tags);
  if (!p->scope) {
    for (UnusedConst *a=leaving->ctx->unused_consts;a;) {
      UnusedConst *next = a->next;
      Var *v = a->var;
      const FeAttrs *va = fe_var_attrs(v);
      if (a->loc.path&&!v->referenced&&
         !(va&&(va->maybe_unused||va->used||va->retain)))
      fe_warn(a->loc,"'%s' defined but not used [-Wunused-const-variable=]",v->name);
      a = next;
    }
    Context *ctx = leaving->ctx;
    free_binding_indexes(ctx,&ctx->linkage);
    parse_dispose(ctx);
    free(ctx);
  } else {
    /* Namespace indexes and AST-independent warnings have been consumed.
       Recycle the inactive Scope at the next sibling block. */
    leaving->parent = leaving->ctx->free_scopes;
    leaving->ctx->free_scopes = leaving;
  }
}
static inline Var *lookup_name(Parser *p,const char *name,uint32_t h,Type **view) {
  if (!h) h = fe_name_hash(name);
  uint32_t bm = bloom32_mask(h);
  unsigned bw = bloom32_word(h, SCOPE_BLOOM_WORDS - 1);
  if (view)*view = NULL;
  for (Scope *s=p->scope;s;s=s->parent) {
    if (s->pending_auto&&(s->pending_auto->name==name||!strcmp(s->pending_auto->name,name)))
    return s->pending_auto;
    if ((s->names.bloom[bw]&bm)!=bm) continue;
    Binding *b = find_hashed(&s->names,name,h);
    if (b) {
      if (view)*view = b->declaration_type;
      return b->var;
    }
  }
  return NULL;
}
Var *p_lookup_hashed(Parser *p,const char *name,uint32_t h) {
  return lookup_name(p,name,h,NULL);
}
Var *p_lookup(Parser *p,const char *name) {
  return p_lookup_hashed(p,name,fe_name_hash(name));
}
bool p_is_typedef_name(Parser *p,const char *name,uint32_t h) {
  if (!p->scope) return false;
  if (!h) h = fe_name_hash(name);
  uint32_t bm = bloom32_mask(h);
  unsigned word = bloom32_word(h, TYPEDEF_FILTER_WORDS - 1);
  if ((p->scope->ctx->typedef_filter[word]&bm)!=bm) return false;
  Var *v = p_lookup_hashed(p,name,h);
  return v && v->kind == V_TYPEDEF;
}
/* An expression can have a scoped declaration type while its Var stays
   the canonical linkage object for storage, relocations, and attributes. */
Var *p_lookup_view_hashed(Parser *p,const char *name,uint32_t h,Type **view) {
  return lookup_name(p,name,h,view);
}
Var *p_lookup_view(Parser *p,const char *name,Type **view) {
  return p_lookup_view_hashed(p,name,fe_name_hash(name),view);
}
static Binding *bind_var(Parser *p,Var *v) {
  if (!v->name) fe_error(v->loc,"declaration requires a name");
  Binding *b = bind(p->scope->ctx,&p->scope->names,v->name);
  if (b->var && b->var!=v) fe_error(v->loc,"redeclaration of '%s' in the same scope",v->name);
  b->var = v;
  if (v->kind==V_TYPEDEF) {
    unsigned word = bloom32_word(b->hash, TYPEDEF_FILTER_WORDS - 1);
    p->scope->ctx->typedef_filter[word] |= bloom32_mask(b->hash);
  }
  return b;
}
void p_bind(Parser *p,Var *v) {
  bind_var(p,v);
}
void p_bind_enumerator(Parser *p,Var *v) {
  Binding *old = bind(p->scope->ctx,&p->scope->names,v->name);
  if (old->var) {
    if (old->var->kind==V_ENUM)
    fe_semantic_error(v->loc,"redeclaration of enumerator '%s'",v->name);
    else fe_semantic_error(v->loc,"'%s' redeclared as a different kind of symbol",v->name);
    fe_note(old->var->loc,"previous declaration of '%s'",v->name);
    return;
  }
  old->var = v;
}
Type *p_tag(Parser *p,const char *name) {
  uint32_t h = fe_name_hash(name);
  uint32_t bm = bloom32_mask(h);
  unsigned bw = bloom32_word(h, SCOPE_BLOOM_WORDS - 1);
  for (Scope *s=p->scope; s; s=s->parent) {
    if ((s->tags.bloom[bw]&bm)!=bm) continue;
    Binding *b = find_hashed(&s->tags,name,h);
    if (b) return b->tag;
  }
  return NULL;
}
void p_bind_tag(Parser *p,const char *name,Type *t) {
  bind(p->scope->ctx,&p->scope->tags,name)->tag = t;
}
Type *p_current_tag(Parser *p,const char *name) {
  Binding *b = find(&p->scope->tags,name);
  return b ? b->tag : NULL;
}

static Stmt *statement(StmtKind k,SrcLoc l) {
  /* Same stable TU-lifetime policy as Expr and Type slabs. */
  static Stmt *next;
  static unsigned left;
  if (!left) {
    left = 256;
    next = fe_alloc(left*sizeof *next);
  }
  Stmt *s = next++;
  --left;
  s->kind = k;
  s->loc = l;
  return s;
}
static Var *variable(VarKind k,const char *name,Type *t,SrcLoc l) {
  static Var *next;
  static unsigned left;
  if (!left) {
    left = 128;
    next = fe_alloc(left*sizeof *next);
  }
  Var *v = next++;
  --left;
  v->kind = k;
  v->name = name;
  v->type = t;
  v->loc = l;
  fe_var_set_link_alignment(v,t?t->align:0);
  return v;
}
static void append_global(Parser *p,Var *v) {
  Context *ctx = p->scope->ctx;
  *ctx->global_tail = v;
  ctx->global_tail = &v->next;
}
static Var *global(Parser *p,VarKind k,const char *name,Type *t,SrcLoc loc,unsigned sc) {
  Scope *file = root(p);
  uint32_t h = fe_name_hash(name);
  Binding *file_binding = file == p->scope ? find_hashed(&file->names,name,h) : NULL;
  if (file_binding && file_binding->var->kind!=k)
  fe_error(loc,"conflicting declaration of '%s'",name);
  Binding *b = find_hashed(&file->ctx->linkage,name,h);
  Var *v;
  if (b) {
    v = b->var;
    if (v->kind==V_GLOBAL_RSP)
    fe_error(loc,"reserved stack register '%s' cannot be redeclared as an ELF symbol",name);
    if (v->kind!=k || !fe_types_compatible(v->type,t,false)) {
      if (file==p->scope&&k==V_OBJECT&&v->kind==V_OBJECT&&p->options&&p->options->c23) {
        /* Parse the remaining declaration/initializer against the rejected
           type without inserting it into linkage or replacing the binding. */
        fe_semantic_error(loc,"conflicting declaration of '%s'",name);
        fe_note(v->loc,"previous declaration of '%s'",name);
        Var *detached = variable(k,name,t,loc);
        detached->internal = !!(sc&SC_STATIC);
        detached->external = true;
        detached->tls = !!(sc&SC_TLS);
        return detached;
      }
      fe_error(loc,"conflicting declaration of '%s'",name);
    }
    if (k==V_OBJECT && v->tls!=!!(sc&SC_TLS))
    fe_error(loc,"thread-local storage disagrees with prior declaration of '%s'",name);
    if (t->align>fe_var_link_alignment(v))fe_var_set_link_alignment(v,t->align);
    if ((sc&SC_STATIC) && !v->internal) fe_error(loc,"static declaration follows external declaration of '%s'",name);
    unsigned effects = v->type->fn_effects | t->fn_effects;
    Type *old_type = v->type;
    if ((v->type->incomplete && !t->incomplete) || (k==V_FUNCTION && t->prototype && (!v->defined || !v->type->prototype))) v->type =
        t;
    if (k==V_FUNCTION)v->type = fe_function_effects(v->type,effects);
    if (k==V_FUNCTION && v->defined && v->type!=old_type && !(v->rare && v->rare->definition_type))
    fe_var_rare_ensure(v)->definition_type = old_type;
  } else {
    v = variable(k,name,t,loc);
    v->internal = !!(sc&SC_STATIC);
    v->external = true;
    v->tls = !!(sc&SC_TLS);
    insert_binding(file->ctx,&file->ctx->linkage,name,h)->var = v;
    append_global(p,v);
  }
  if (p->scope==file) {
    if (!file_binding) file_binding = insert_binding(file->ctx,&file->names,name,h);
    file_binding->var = v;
  }
  return v;
}
/* GNU89 treats a call to an undeclared name as if the innermost
   block had declared extern int name(). Keep that nonprototype view
   even if the canonical linkage object already has a prototype. */
Var *p_implicit_function(Parser *p,Tok name,Type **view) {
  Type *t = fe_basic(TY_FN,0);
  t->ms_abi = p->options->x64_default_ms_abi;
  t->base = fe_integer(32,false,3);
  Var *v = global(p,V_FUNCTION,name.text,t,name.loc,SC_EXTERN);
  if (p->options->warn_implicit_function>0||
     (!p->options->warn_implicit_function&&p->options->wall))
  fe_group_warn(name.loc,p->options->implicit_function_severity,
                  "implicit declaration of function '%s' [-Wimplicit-function-declaration]",name.text);
  bind_var(p,v)->declaration_type = t;
  *view = t;
  return v;
}
static void bind_record_extern(Parser *p,Var *v,Type *t,SrcLoc loc) {
  Type *visible = NULL;
  Var *prior = p_lookup_view(p,v->name,&visible);
  Type *view = t;
  if (prior==v) {
    if (!visible)visible = v->type;
    if (!fe_types_compatible(visible,t,false)) {
      fe_semantic_error(loc,"conflicting declaration of '%s'",v->name);
      view = visible;
    } else view = fe_composite_types(visible,t);
  }
  Binding *b = bind_var(p,v);
  b->declaration_type = view == v->type ? NULL : view;
}
static Var *type_alias(Parser *p,const char *name,Type *t,SrcLoc loc) {
  Binding *b = find(&p->scope->names,name);
  if (b && b->var->kind==V_TYPEDEF) {
    if (!fe_types_identical(t,b->var->type)||p_is_vm(t))
    fe_semantic_error(loc,"redefinition of typedef '%s'",name);
    return b->var;
  }
  Var *v = variable(V_TYPEDEF,name,t,loc);
  p_bind(p,v);
  return v;
}
static Tok ident(Parser *p) {
  Tok t = p_next(p);
  if (t.kind!=T_IDENT) fe_error(t.loc,"expected identifier, got '%s'",t.text);
  return t;
}
static Label *new_label(Parser *p,Tok t,bool local) {
  p_check_c23_identifier(p,t);
  Context *c = p->scope->ctx;
  Label *l = parse_alloc(c,sizeof(*l));
  *l = (Label){
    .name = t.text, .key = t.text, .loc = t.loc, .local = local,
    .next = c->labels
  };
  if (local) {
    /* C identifiers cannot collide with this generated name. Retain the
       source spelling separately for diagnostics and asm-goto operands. */
    size_t n = strlen(t.text)+50;
    char *key = fe_ast_alloc(n);
    snprintf(key,n,".c23.local_label.%u.%s",c->unique++,t.text);
    l->key = key;
    l->scope_next = p->scope->labels;
    p->scope->labels = l;
  }
  return c->labels = l;
}
static Label *find_label(Parser *p,Tok t) {
  for (Scope *s=p->scope;s;s=s->parent) {
    for (Label *l=s->labels;l;l=l->scope_next)if (!strcmp(l->name,t.text))return l;
    if (s->function_entry)break;
  }
  for (Label *l=p->scope->ctx->labels;l;l=l->next)
  if (!l->local&&!strcmp(l->name,t.text))return l;
  return NULL;
}
static Label *label(Parser *p,Tok t) {
  Label *l = find_label(p,t);
  return l ? l : new_label(p,t,false);
}
const char *p_use_label(Parser *p,Tok name) {
  if (!p->function)fe_error(name.loc,"label reference outside function");
  Label *l = label(p,name);
  l->addressed = true;
  return l->key;
}
static const char *jump_label(Parser *p,Tok name,SrcLoc at) {
  Label *l = label(p,name);
  Jump *j = parse_alloc(p->scope->ctx,sizeof(*j));
  *j = (Jump){
    .origin = p->scope->vm, .expr = p->scope->ctx->stmt_expr, .loc = at,
    .next = l->uses
  };
  l->uses = j;
  return l->key;
}
static void local_labels(Parser *p) {
  while (fe_eq(p_peek(p),"__label__")) {
    Tok kw = p_next(p);
    if (!p->options||!p->options->gnu)fe_error(kw.loc,"local label declarations require GNU mode");
    p_pedantic(p,kw.loc,"ISO C forbids label declarations");
    do {
      Tok t = ident(p);
      for (Label *l=p->scope->labels;l;l=l->scope_next)
      if (!strcmp(l->name,t.text))fe_error(t.loc,"duplicate local label declaration '%s'",t.text);
      new_label(p,t,true);
    } while (p_accept(p,","));
    p_expect(p,";");
  }
}
/* Branches may leave any number of VM declarations but cannot enter their
 * scope from outside. Scopes share chain prefixes, so sibling blocks at the
 * same nesting depth remain distinguishable. */
static bool can_jump(VM *from,VM *to) {
  while (from && from!=to) from = from->previous;
  return from == to;
}
struct InlineStorage {
  Var *function;
  SrcLoc loc;
  const char *name;
  InlineStorage *next;
};
void p_record_inline_storage(Parser *p,Type *type,SrcLoc loc,const char *name) {
  Var *fn = p->function;
  if (!fn||fn->internal||!fn->inline_definition||fn->inline_def_gnu||fn->inline_file_external)return;
  for (;type->kind==TY_ARRAY&&!type->is_const;type=type->base) {}
  if (type->is_const)return;
  InlineStorage *item = parse_alloc(p->scope->ctx,sizeof(*item));
  Context *ctx = p->scope->ctx;
  *item = (InlineStorage){fn, loc, name, ctx->inline_storage};
  ctx->inline_storage = item;
}
static void check_inline_storage(Parser *p) {
  const FeOptions *o = p->options;
  /* A later extern or non-inline declaration can make this an external
     definition. Diagnose only after determining its linkage for the TU. */
  for (InlineStorage *item=p->scope->ctx->inline_storage;item;item=item->next) {
    Var *fn = item->function;
    if (!fn->inline_only||fn->inline_def_gnu)continue;
    const char *object = item->name ? item->name : "compound literal";
    if (o&&(o->pedantic_errors||(o->werror&&!o->quiet)))
    fe_semantic_error(item->loc,"'%s' is static but declared in inline function '%s' which is not static",object,fn->name);
    else fe_warn(item->loc,"'%s' is static but declared in inline function '%s' which is not static",object,fn->name);
  }
}
static bool is_assert(Parser *p) {
  return fe_eq(p_peek(p),"static_assert") || fe_eq(p_peek(p),"_Static_assert");
}
void p_static_assertion(Parser *p) {
  SrcLoc loc = p_next(p).loc;
  p_expect(p,"(");
  Expr *e = p_assignment(p);
  const char *msg = NULL;
  if (p_accept(p,",")) {
    Tok t = p_next(p);
    if (t.kind!=T_STRING) fe_error(t.loc,"static assertion message must be a string literal");
    msg = t.text;
    while (p_peek(p).kind==T_STRING) p_next(p);
  } else if (!p->extension_expression)
  fe_c23_extension(p->options,loc,"omitting the string in 'static_assert'");
  p_expect(p,")");
  p_expect(p,";");
  if (!fe_is_integer(e->type))fe_semantic_error(e->loc,"static assertion expression is not an integer");
  else if (!p_const_truth(p,e)) {
    if (msg)fe_semantic_error(loc,"static assertion failed: %s",msg);
    else fe_semantic_error(loc,"static assertion failed");
  }
}
static Stmt *block(Parser *p,bool new_scope);
/* A legacy identifier list carries declaration order separately from the
   parameter declaration list. Neither order may change at the ABI boundary. */
#include "parser_declarations.inc"
#include "parser_statements.inc"
static const char *linked_name(const Var *v) {
  const char *an = fe_var_asm_name(v);
  return an ? an : v->name;
}
static bool has_alias(const Var *v) {
  const FeAttrs *va = fe_var_attrs(v);
  return va && va->alias;
}
static bool is_alias_target(const Var *v) {
  return (v->kind==V_OBJECT||v->kind==V_FUNCTION) && (v->defined || has_alias(v));
}
static void link_aliases(Parser *p) {
  /* The argument names an ELF symbol, not necessarily a C identifier.
     Probe the common C spelling first and scan for explicit asm labels
     only when necessary. Every target must be defined in this unit. */
  for (Var *v=p->globals;v;v=v->next)if (has_alias(v)) {
    const FeAttrs *va = fe_var_attrs(v);
    const char *name = va->alias;
    Binding *b = find(&p->scope->ctx->linkage,name);
    Var *target = b && is_alias_target(b->var) && !strcmp(linked_name(b->var),name)
        ? b->var : NULL;
    if (!target)for (Var *x=p->globals;x;x=x->next)
    if (is_alias_target(x)&&!strcmp(linked_name(x),name)) {
      target = x;
      break;
    }
    if (!target)fe_error(va->loc,"alias '%s' names undefined symbol '%s'",v->name,name);
    if (fe_posit_signature(target->type))
    fe_error(va->loc,"posit function cannot be exposed through an ELF alias");
    if (!strcmp(linked_name(v),name))
    fe_error(va->loc,"alias '%s' names its own assembler symbol",v->name);
    if (v->kind!=target->kind || v->tls!=target->tls)
    fe_error(va->loc,"alias '%s' has a different symbol kind from '%s'",v->name,name);
    fe_var_rare_ensure(v)->link_alias = target;
  }
  for (Var *v=p->globals;v;v=v->next)if (fe_var_link_alias(v)) {
    const FeAttrs *va = fe_var_attrs(v);
    Var *slow = v, *fast = v;
    while (fe_var_link_alias(fast)&&fe_var_link_alias(fe_var_link_alias(fast))) {
      slow = fe_var_link_alias(slow);
      fast = fe_var_link_alias(fe_var_link_alias(fast));
      if (slow==fast)fe_error(va->loc,"cyclic alias starting at '%s'",v->name);
    }
    Var *target = v;
    while (fe_var_link_alias(target))target = fe_var_link_alias(target);
    /* Flatten chains, even across weak intermediate names: overriding an
       intermediate alias at link time must not change this alias's value. */
    for (Var *x=v;x!=target;) {
      Var *next = fe_var_link_alias(x);
      fe_var_rare_ensure(x)->link_alias = target;
      x = next;
    }
    const FeAttrs *ta = fe_var_attrs(target);
    if (va->section&&(!ta||!ta->section||
                          strcmp(va->section,ta->section)))
    fe_error(va->loc,"alias '%s' must use the same section as its target",v->name);
    if (v->kind==V_FUNCTION&&(v->type->ms_abi||target->type->ms_abi||v->type->preserve_none||target->type->preserve_none)&&
       (!v->type->prototype||!target->type->prototype||
        !fe_types_compatible(v->type,target->type,true)))
    fe_error(va->loc,"ms_abi alias '%s' requires the same calling convention and prototype as its target",v->name);
    if (v->kind==V_OBJECT) {
      if (fe_var_link_alignment(v)>fe_var_link_alignment(target))
      fe_error(va->loc,"alias '%s' requires greater alignment than its target",v->name);
      if (v->type->incomplete&&fe_types_compatible(v->type,target->type,true))v->type =
          target->type;
      if (v->type->incomplete)fe_error(va->loc,"alias '%s' has incomplete type",v->name);
    }
    /* An alias definition emits no extra storage or body, but a retained
       alias must retain the defining section of the actual symbol. */
    if (va->retain) {
      FeAttrs retain = {.loc = va->loc, .retain = true};
      fe_attr_merge(&fe_var_rare_ensure(target)->attrs,&retain);
    }
    if (va->used||!v->internal)target->referenced = true;
    v->defined = true;
  }
}
Var *fe_parse(const Tokens *tokens,const FeOptions *options) {
  Parser p = {
    .pragma_xfeatures = options ? options->x64_subfeatures : 0,
    .toks = tokens->data, .len = tokens->len, .options = options
  };
  p_enter(&p);
  p.eof = (Tok){
    .kind = T_EOF, .text = "", .loc = p.len ? p.toks[p.len-1].loc : (SrcLoc){0}
  };
  p_init_type_words(&p);
  /* Match the GNU x86-64 builtin typedefs, not keywords or predefines:
     a matching typedef in a system header can redeclare either name. */
  if (!options||(options->target!=FE_TARGET_WASM32&&!options->assembler_i386)) {
    type_alias(&p,"__int128_t",fe_integer(128,false,6),(SrcLoc){0});
    type_alias(&p,"__uint128_t",fe_integer(128,true,6),(SrcLoc){0});
  }
  while (p_peek(&p).kind!=T_EOF) {
    if (p_peek(&p).kind==T_X64_TARGET_PRAGMA) {
      p.pragma_xfeatures = fe_token_hash(&p.toks[p.pos++]);
      continue;
    }
    if (p_accept(&p,";")) continue;
    size_t before = p.pos;
    if (bracket_attributes(&p)) {
      if (fe_eq(p_peek(&p),";")) {
        p.pos = before;
        fe_attr_validate(&p,p_statement_attrs(&p),ATTR_FILE_ATTR_DECL);
        p_expect(&p,";");
        continue;
      }
      if (is_assert(&p)) fe_error(p_peek(&p).loc,"attributes cannot precede a static assertion");
      p.pos = before;
    }
    Tok start = p_peek(&p);
    if (fe_eq(start,"__asm__") || fe_eq(start,"__asm") ||
        (fe_bare_asm(options) && fe_eq(start,"asm"))) {
      p_next(&p);
      p_expect(&p,"(");
      Tok tok = p_peek(&p);
      if (tok.kind!=T_STRING || tok.text[0]!='"') fe_error(tok.loc,"file-scope asm requires ordinary string literal");
      Expr *e = p_assignment(&p);
      if (e->kind!=X_STRING || !e->len || e->len!=strlen(e->str_bytes)+1)
      fe_error(tok.loc,"invalid file-scope assembler string");
      p_expect(&p,")");
      p_expect(&p,";");
      Var *v = variable(V_MODULE_ASM,NULL,NULL,start.loc);
      v->initializer = e;
      append_global(&p,v);
      continue;
    }
    declaration(&p,true);
  }
  if (p.nodiscard_calls)
  for (Var *v=p.globals;v;v=v->next) fe_attr_value(&p,fe_var_initializer(v));
  for (Var *v=p.globals;v;v=v->next) {
    if (fe_posit_signature(v->type)&&v->referenced&&!fe_var_body(v))
    fe_error(v->loc,"referenced posit function must be defined in this translation unit");
    if (v->kind==V_FUNCTION&&v->body&&!v->internal&&v->inline_definition) {
      v->inline_only = v->inline_def_gnu
          ? v->inline_def_extern : !v->inline_file_external;
      const FeAttrs *va = fe_var_attrs(v);
      if (v->inline_only&&va&&(va->ctor_priority||va->dtor_priority))
      fe_error(v->loc,"constructor or destructor definition must emit an out-of-line body");
      if (v->inline_only) {
        v->defined = false;
        v->external = true;
      }
    }
    if (v->kind!=V_OBJECT || !v->defined || !v->type->incomplete || has_alias(v)) continue;
    /* Its required completeness was checked at the point of definition;
       do not silently complete a C23 TLS array as a tentative definition. */
    if (v->tls&&options&&options->c23)continue;
    if (v->type->kind!=TY_ARRAY || v->type->base->incomplete) fe_error(v->loc,"incomplete definition of '%s'",v->name);
    Type *t = fe_ast_alloc(sizeof(*t));
    *t = *v->type;
    t->count = 1;
    t->size = t->base->size;
    t->incomplete = false;
    v->type = t;
  }
  check_inline_storage(&p);
  link_aliases(&p);
  if (options&&options->hosted&&options->x64_default_ms_abi) {
    for (const Var *v=p.globals;v;v=v->next)
    if (v->kind==V_FUNCTION&&!v->internal&&(v->defined||fe_var_link_alias(v))&&
         v->type->ms_abi&&!strcmp(linked_name(v),"main"))
    fe_error(v->loc,"hosted ELF main requires sysv_abi with -mabi=ms");
  }
  p_leave(&p);
  return p.globals;
}
