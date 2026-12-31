/* Original translation-unit and statement parser for the AIR C frontend. */
#include "asm_air.h"
#include "../posit_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#if FE_HOST_ASAN
# include <sanitizer/asan_interface.h>
#endif

enum { SMALL_BINDINGS=4, BUCKETS=64, SCOPE_BLOOM_WORDS=2 };
typedef struct Binding Binding;
struct Binding {
  const char *name; Var *var;
  union { Type *tag,*declaration_type; };
  Binding *next;
  uint32_t hash;
};
typedef struct {
  Binding *small[SMALL_BINDINGS],**ordered,**expanded;
  size_t count,capacity;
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
struct VM { VM *previous; };
typedef struct ExprScope ExprScope;
struct ExprScope { ExprScope *previous; };
typedef struct Jump Jump;
struct Jump { VM *origin; ExprScope *expr; SrcLoc loc; Jump *next; };
typedef struct Label Label;
struct Label {
  const char *name,*key; SrcLoc loc;
  bool defined,addressed,local,named_used;
  VM *target; ExprScope *expr; Jump *uses;
  Stmt *definition;
  Label *next,*scope_next;
  FeAttrs *attrs;
};
typedef struct NamedControl NamedControl;
struct NamedControl { Label *label; Stmt *target; NamedControl *outer; };
typedef unsigned __int128 CaseWord;
typedef struct Case Case;
/* Accepted case ranges stay sorted and pairwise disjoint; overlap tests are a
   binary search instead of a scan of every earlier case. */
struct Case { CaseWord low,high; };
typedef struct Switch Switch;
struct Switch {
  Type *control; Case *cases; unsigned ncases,casecap; unsigned domain_bits;
  bool domain_uns,has_default,has_fallthrough;
  Switch *outer; VM *origin; ExprScope *expr;
};
typedef struct InlineStorage InlineStorage;
typedef struct UnusedConst UnusedConst;
struct UnusedConst { Var *var; SrcLoc loc; UnusedConst *next; };
enum { UNUSED_CONST_RECORDED = 1u<<8 };
enum { BINDING_BLOCK_N=256 };
typedef struct BindingBlock { struct BindingBlock *next; Binding nodes[BINDING_BLOCK_N]; } BindingBlock;
enum { TYPEDEF_FILTER_WORDS = 32, INDEX_CLASSES=sizeof(size_t)*CHAR_BIT };
typedef struct ParseBlock {
  struct ParseBlock *next;
  size_t used,capacity;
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
  Scope *parent; Bindings names,tags; Context *ctx; VM *vm;
  Label *labels; Var *pending_auto; bool function_entry;
};

/* Parser-only state does not escape p_parse: the AST refers to declarations
 * and types independently of lexical binding, VM and label bookkeeping.
 * Stable chunks release as a unit once all diagnostics have consumed it. */
static void *parse_alloc(Context *ctx,size_t bytes) {
  const size_t align=_Alignof(max_align_t);
  if(!bytes)bytes=1;
  if(bytes>SIZE_MAX-(align-1))fe_error((SrcLoc){0},"parser arena overflow");
  size_t need=(bytes+align-1)&~(align-1);
#if FE_HOST_ASAN
  if(need>SIZE_MAX-align)fe_error((SrcLoc){0},"parser arena overflow");
  need+=align;
#endif
  ParseBlock *b=ctx->parse_blocks;
  if(!b||need>b->capacity-b->used){
    size_t cap=need<65536?65536:need;
    if(cap>SIZE_MAX-sizeof *b)fe_error((SrcLoc){0},"parser arena overflow");
    b=calloc(1,sizeof *b+cap);
    if(!b)fe_error((SrcLoc){0},"out of memory");
    b->capacity=cap;b->next=ctx->parse_blocks;ctx->parse_blocks=b;
#if FE_HOST_ASAN
    __asan_poison_memory_region(b->data,cap);
#endif
  }
  void *out=(char *)b->data+b->used;b->used+=need;
#if FE_HOST_ASAN
  __asan_unpoison_memory_region(out,bytes);
#endif
  return out;
}
static void parse_dispose(Context *ctx) {
  while(ctx->parse_blocks){
    ParseBlock *b=ctx->parse_blocks;ctx->parse_blocks=b->next;free(b);
  }
}
static unsigned index_class(size_t n) {
  unsigned k=0;
  while(n>1){n>>=1;++k;}
  return k;
}
static Binding **index_alloc(Context *ctx,size_t capacity) {
  unsigned k=index_class(capacity);
  IndexBlock *b=ctx->index_free[k];
  if(b){
    ctx->index_free[k]=b->next;
#if FE_HOST_ASAN
    __asan_unpoison_memory_region(b->slots,capacity*sizeof *b->slots);
#endif
    memset(b->slots,0,capacity*sizeof *b->slots);
  }else{
    if(capacity>(SIZE_MAX-sizeof *b)/sizeof *b->slots)
      fe_error((SrcLoc){0},"too many declarations in one namespace");
    b=parse_alloc(ctx,sizeof *b+capacity*sizeof *b->slots);
    b->capacity=capacity;
  }
  return b->slots;
}
static void index_release(Context *ctx,Binding **slots) {
  if(!slots)return;
  IndexBlock *b=(IndexBlock *)((char *)slots - offsetof(IndexBlock,slots));
  unsigned k=index_class(b->capacity);
#if FE_HOST_ASAN
  __asan_poison_memory_region(slots,b->capacity*sizeof *slots);
#endif
  b->next=ctx->index_free[k];ctx->index_free[k]=b;
}

Tok p_next(Parser *p) {
  Tok t=p_peek(p); if (p->pos<p->len) ++p->pos;
  if(t.kind==T_X64_TARGET_PRAGMA)fe_error(t.loc,"#pragma GCC target option must be between file-scope declarations");
  return t;
}
Tok p_expect(Parser *p,const char *s) {
  Tok t=p_next(p);
  if (!fe_eq(t,s)) fe_error(t.loc,"expected '%s', got '%s'",s,t.text);
  return t;
}

static unsigned binding_bucket(const Binding *b) { return b->hash&(BUCKETS-1); }
static Binding *first_binding(const Bindings *table,unsigned bucket) {
  if(table->ordered)return table->ordered[bucket];
  for(size_t i=0;i<table->count;i++){
    Binding *b=table->small[i];unsigned current=binding_bucket(b);
    if(current==bucket)return b;
    if(current>bucket)break;
  }
  return NULL;
}
static Binding *find_hashed(const Bindings *table,const char *s,uint32_t h) {
  /* Large namespaces use a flat open-addressed table (no linked-list pointer
   * chasing); interned spellings short-circuit on pointer identity. */
  if(table->expanded) {
    size_t mask=table->capacity-1, idx=(size_t)h&mask;
    for(;;){
      Binding *b=table->expanded[idx];
      if(!b)return NULL;
      if(b->name==s||(b->hash==h&&!strcmp(b->name,s)))return b;
      idx=(idx+1)&mask;
    }
  } else if(table->ordered) {
    for(Binding *b=table->ordered[h&(BUCKETS-1)];b;b=b->next)
      if(b->name==s||(b->hash==h&&!strcmp(b->name,s)))return b;
  } else {
    for(size_t i=0;i<table->count;i++){
      Binding *b=table->small[i];
      if(b->name==s||(b->hash==h&&!strcmp(b->name,s)))return b;
    }
  }
  return NULL;
}
static Binding *find(const Bindings *table,const char *s) {
  return table->count?find_hashed(table,s,fe_name_hash(s)):NULL;
}
static void grow_bindings(Context *ctx,Bindings *table) {
  if(table->capacity>SIZE_MAX/2/sizeof(Binding *))
    fe_error((SrcLoc){0},"too many declarations in one namespace");
  size_t capacity=table->capacity?table->capacity*2:BUCKETS*8;
  Binding **expanded=index_alloc(ctx,capacity);
  size_t mask=capacity-1;
  /* Keep the original bucket chains for identical warning iteration order,
     while lookups use a flat linear-probed open-addressed array. */
  for(unsigned i=0;i<BUCKETS;i++)for(Binding *b=table->ordered[i];b;b=b->next){
    size_t idx=(size_t)b->hash&mask;
    while(expanded[idx])idx=(idx+1)&mask;
    expanded[idx]=b;
  }
  index_release(ctx,table->expanded);table->expanded=expanded;table->capacity=capacity;
}
static void promote_bindings(Context *ctx,Bindings *table) {
  table->ordered=index_alloc(ctx,BUCKETS);
  /* Visit in reverse so a bucket head is the newest binding in that bucket.
     The within-bucket links and individual binding addresses are unchanged. */
  for(size_t i=table->count;i>0;i--){
    Binding *b=table->small[i-1];
    table->ordered[binding_bucket(b)]=b;
  }
}
static void free_binding_indexes(Context *ctx,Bindings *table) {
  index_release(ctx,table->ordered);
  index_release(ctx,table->expanded);
}
static Binding *new_binding(Context *ctx) {
  if(!ctx->binding_blocks||ctx->binding_used==BINDING_BLOCK_N){
    BindingBlock *block=parse_alloc(ctx,sizeof *block);
    block->next=ctx->binding_blocks;ctx->binding_blocks=block;ctx->binding_used=0;
  }
  return &ctx->binding_blocks->nodes[ctx->binding_used++];
}
/* The caller already checked this namespace with the same spelling hash. */
static Binding *insert_binding(Context *ctx,Bindings *table,const char *name,uint32_t h) {
  if(!table->ordered&&table->count==SMALL_BINDINGS)promote_bindings(ctx,table);
  if(table->expanded ? (table->count*10>=table->capacity*6) : (table->count>=BUCKETS*2))grow_bindings(ctx,table);
  unsigned i=h&(BUCKETS-1);
  Binding *b=new_binding(ctx);b->name=name;b->hash=h;
  if(table->ordered){
    b->next=table->ordered[i];table->ordered[i]=b;
  }else{
    /* Match the diagnostic walk: ascending bucket, newest within bucket. */
    size_t at=0;
    while(at<table->count&&binding_bucket(table->small[at])<i)at++;
    if(at<table->count&&binding_bucket(table->small[at])==i)b->next=table->small[at];
    for(size_t j=table->count;j>at;j--)table->small[j]=table->small[j-1];
    table->small[at]=b;
  }
  table->count++;
  table->bloom[bloom32_word(h, SCOPE_BLOOM_WORDS - 1)] |= bloom32_mask(h);
  if(table->expanded){
    size_t mask=table->capacity-1, idx=(size_t)h&mask;
    while(table->expanded[idx])idx=(idx+1)&mask;
    table->expanded[idx]=b;
  }
  return b;
}
static Scope *root(Parser *p) {
  Scope *s=p->scope;
  while (s->parent) s=s->parent;
  return s;
}
static Binding *bind(Context *ctx,Bindings *table,const char *name) {
  uint32_t h=fe_name_hash(name);
  Binding *b=find_hashed(table,name,h);
  return b?b:insert_binding(ctx,table,name,h);
}
void p_enter(Parser *p) {
  Context *ctx=p->scope?p->scope->ctx:fe_alloc(sizeof(Context));
  Scope *s=ctx->free_scopes;
  if(s){ctx->free_scopes=s->parent;memset(s,0,sizeof *s);}
  else s=parse_alloc(ctx,sizeof(*s));
  s->parent=p->scope;s->ctx=ctx;
  if (!s->parent) ctx->global_tail=&p->globals; else s->vm=s->parent->vm;
  p->scope=s;
}
bool p_file_scope(Parser *p) { return p->scope && !p->scope->parent; }
static void warn_unused_binding(Parser *p,Binding *b) {
  Var *v=b->var;
  const FeAttrs *va=fe_var_attrs(v);
  if(v->unused_check && v->unused_check!=UNUSED_CONST_RECORDED && !v->referenced &&
     !(va && va->maybe_unused) && fe_attr_enabled(p->options,v->unused_check))
    fe_warn(v->loc,"unused %s '%s'",v->unused_check==FE_UNUSED_PARAMETER?"parameter":"variable",b->name);
}
/* File-scope read-only objects have their own GCC diagnostic. Level 1
   uses the logical filename, as GCC does for #line and GNU linemarkers;
   level 2 includes user headers but leaves system headers alone. */
static void record_unused_const(Parser *p,Var *v,Type *t,Tok site){
  while(t->kind==TY_ARRAY)t=t->base;
  int level=fe_unused_const_level(p->options);
  const char *main=p->options?p->options->diagnostic_main_file:NULL;
  bool warn=level&&!t->is_volatile&&!site.system_header&&
    (level==2||!main||!strcmp(site.loc.path,main));
  if(v->unused_check==UNUSED_CONST_RECORDED){
    /* The latest declaration represents a tentative definition until a
       real initializer fixes its source location. */
    for(UnusedConst *a=p->scope->ctx->unused_consts;a;a=a->next)if(a->var==v){
      a->loc=warn?site.loc:(SrcLoc){0};break;
    }
  }else if(warn){
    UnusedConst *a=parse_alloc(p->scope->ctx,sizeof(*a));
    *a=(UnusedConst){v,site.loc,p->scope->ctx->unused_consts};
    p->scope->ctx->unused_consts=a;
    v->unused_check=UNUSED_CONST_RECORDED;
  }
}
static bool file_const_type(Type *t){
  for(;t->kind==TY_ARRAY;t=t->base)if(t->is_const)return true;
  return t->is_const;
}
void p_leave(Parser *p) {
  Scope *leaving=p->scope;
  Bindings *names=&leaving->names;
  if(fe_attr_enabled(p->options,FE_UNUSED_VARIABLE|FE_UNUSED_PARAMETER)){
    if(names->ordered){
      for(unsigned i=0;i<BUCKETS;i++)for(Binding *b=names->ordered[i];b;b=b->next)
        warn_unused_binding(p,b);
    }else{
      for(size_t i=0;i<names->count;i++)warn_unused_binding(p,names->small[i]);
    }
  }
  /* The AST references declarations and types independently of the scope. */
  p->scope=leaving->parent;
  free_binding_indexes(leaving->ctx,names);free_binding_indexes(leaving->ctx,&leaving->tags);
  if(!p->scope){
    for(UnusedConst *a=leaving->ctx->unused_consts;a;){
      UnusedConst *next=a->next;
      Var *v=a->var;
      const FeAttrs *va=fe_var_attrs(v);
      if(a->loc.path&&!v->referenced&&
         !(va&&(va->maybe_unused||va->used||va->retain)))
        fe_warn(a->loc,"'%s' defined but not used [-Wunused-const-variable=]",v->name);
      a=next;
    }
    Context *ctx=leaving->ctx;
    free_binding_indexes(ctx,&ctx->linkage);
    parse_dispose(ctx);
    free(ctx);
  }else{
    /* Namespace indexes and AST-independent warnings have been consumed.
       Recycle the inactive Scope at the next sibling block. */
    leaving->parent=leaving->ctx->free_scopes;
    leaving->ctx->free_scopes=leaving;
  }
}
static inline Var *lookup_name(Parser *p,const char *name,uint32_t h,Type **view) {
  if(!h) h=fe_name_hash(name);
  uint32_t bm=bloom32_mask(h);
  unsigned bw=bloom32_word(h, SCOPE_BLOOM_WORDS - 1);
  if(view)*view=NULL;
  for(Scope *s=p->scope;s;s=s->parent){
    if(s->pending_auto&&(s->pending_auto->name==name||!strcmp(s->pending_auto->name,name)))
      return s->pending_auto;
    if((s->names.bloom[bw]&bm)!=bm) continue;
    Binding *b=find_hashed(&s->names,name,h);
    if(b){if(view)*view=b->declaration_type;return b->var;}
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
  if(!p->scope) return false;
  if(!h) h=fe_name_hash(name);
  uint32_t bm=bloom32_mask(h);
  unsigned word=bloom32_word(h, TYPEDEF_FILTER_WORDS - 1);
  if((p->scope->ctx->typedef_filter[word]&bm)!=bm) return false;
  Var *v=p_lookup_hashed(p,name,h);
  return v && v->kind==V_TYPEDEF;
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
  Binding *b=bind(p->scope->ctx,&p->scope->names,v->name);
  if (b->var && b->var!=v) fe_error(v->loc,"redeclaration of '%s' in the same scope",v->name);
  b->var=v;
  if (v->kind==V_TYPEDEF) {
    unsigned word=bloom32_word(b->hash, TYPEDEF_FILTER_WORDS - 1);
    p->scope->ctx->typedef_filter[word] |= bloom32_mask(b->hash);
  }
  return b;
}
void p_bind(Parser *p,Var *v) { bind_var(p,v); }
void p_bind_enumerator(Parser *p,Var *v) {
  Binding *old=bind(p->scope->ctx,&p->scope->names,v->name);
  if(old->var){
    if(old->var->kind==V_ENUM)
      fe_semantic_error(v->loc,"redeclaration of enumerator '%s'",v->name);
    else fe_semantic_error(v->loc,"'%s' redeclared as a different kind of symbol",v->name);
    fe_note(old->var->loc,"previous declaration of '%s'",v->name);
    return;
  }
  old->var=v;
}
Type *p_tag(Parser *p,const char *name) {
  uint32_t h=fe_name_hash(name);
  uint32_t bm=bloom32_mask(h);
  unsigned bw=bloom32_word(h, SCOPE_BLOOM_WORDS - 1);
  for (Scope *s=p->scope; s; s=s->parent) {
    if((s->tags.bloom[bw]&bm)!=bm) continue;
    Binding *b=find_hashed(&s->tags,name,h); if (b) return b->tag;
  }
  return NULL;
}
void p_bind_tag(Parser *p,const char *name,Type *t) {
  bind(p->scope->ctx,&p->scope->tags,name)->tag=t;
}
Type *p_current_tag(Parser *p,const char *name) {
  Binding *b=find(&p->scope->tags,name); return b?b->tag:NULL;
}

static Stmt *statement(StmtKind k,SrcLoc l) {
  /* Same stable TU-lifetime policy as Expr and Type slabs. */
  static Stmt *next;static unsigned left;
  if(!left){left=256;next=fe_alloc(left*sizeof *next);}
  Stmt *s=next++;--left;s->kind=k;s->loc=l;return s;
}
static Var *variable(VarKind k,const char *name,Type *t,SrcLoc l) {
  static Var *next;static unsigned left;
  if(!left){left=128;next=fe_alloc(left*sizeof *next);}
  Var *v=next++;--left;v->kind=k;v->name=name;v->type=t;v->loc=l;fe_var_set_link_alignment(v,t?t->align:0);return v;
}
static void append_global(Parser *p,Var *v) {
  Context *ctx=p->scope->ctx; *ctx->global_tail=v; ctx->global_tail=&v->next;
}
static Var *global(Parser *p,VarKind k,const char *name,Type *t,SrcLoc loc,unsigned sc) {
  Scope *file=root(p);
  uint32_t h=fe_name_hash(name);
  Binding *file_binding=file==p->scope?find_hashed(&file->names,name,h):NULL;
  if (file_binding && file_binding->var->kind!=k)
    fe_error(loc,"conflicting declaration of '%s'",name);
  Binding *b=find_hashed(&file->ctx->linkage,name,h);
  Var *v;
  if (b) {
    v=b->var;
    if(v->kind==V_GLOBAL_RSP)
      fe_error(loc,"reserved stack register '%s' cannot be redeclared as an ELF symbol",name);
    if (v->kind!=k || !fe_types_compatible(v->type,t,false)) {
      if(file==p->scope&&k==V_OBJECT&&v->kind==V_OBJECT&&p->options&&p->options->c23){
        /* Parse the remaining declaration/initializer against the rejected
           type without inserting it into linkage or replacing the binding. */
        fe_semantic_error(loc,"conflicting declaration of '%s'",name);
        fe_note(v->loc,"previous declaration of '%s'",name);
        Var *detached=variable(k,name,t,loc);
        detached->internal=!!(sc&SC_STATIC);detached->external=true;detached->tls=!!(sc&SC_TLS);
        return detached;
      }
      fe_error(loc,"conflicting declaration of '%s'",name);
    }
    if (k==V_OBJECT && v->tls!=!!(sc&SC_TLS))
      fe_error(loc,"thread-local storage disagrees with prior declaration of '%s'",name);
    if(t->align>fe_var_link_alignment(v))fe_var_set_link_alignment(v,t->align);
    if ((sc&SC_STATIC) && !v->internal) fe_error(loc,"static declaration follows external declaration of '%s'",name);
    unsigned effects=v->type->fn_effects|t->fn_effects;
    Type *old_type=v->type;
    if ((v->type->incomplete && !t->incomplete) || (k==V_FUNCTION && t->prototype && (!v->defined || !v->type->prototype))) v->type=t;
    if(k==V_FUNCTION)v->type=fe_function_effects(v->type,effects);
    if(k==V_FUNCTION && v->defined && v->type!=old_type && !(v->rare && v->rare->definition_type))
      fe_var_rare_ensure(v)->definition_type=old_type;
  } else {
    v=variable(k,name,t,loc);
    v->internal=!!(sc&SC_STATIC); v->external=true; v->tls=!!(sc&SC_TLS);
    insert_binding(file->ctx,&file->ctx->linkage,name,h)->var=v;
    append_global(p,v);
  }
  if (p->scope==file) {
    if (!file_binding) file_binding=insert_binding(file->ctx,&file->names,name,h);
    file_binding->var=v;
  }
  return v;
}
/* GNU89 treats a call to an undeclared name as if the innermost
   block had declared extern int name(). Keep that nonprototype view
   even if the canonical linkage object already has a prototype. */
Var *p_implicit_function(Parser *p,Tok name,Type **view) {
  Type *t=fe_basic(TY_FN,0);
  t->ms_abi=p->options->x64_default_ms_abi;
  t->base=fe_integer(32,false,3);
  Var *v=global(p,V_FUNCTION,name.text,t,name.loc,SC_EXTERN);
  if(p->options->warn_implicit_function>0||
     (!p->options->warn_implicit_function&&p->options->wall))
    fe_group_warn(name.loc,p->options->implicit_function_severity,
                  "implicit declaration of function '%s' [-Wimplicit-function-declaration]",name.text);
  bind_var(p,v)->declaration_type=t;
  *view=t;
  return v;
}
static void bind_record_extern(Parser *p,Var *v,Type *t,SrcLoc loc) {
  Type *visible=NULL;Var *prior=p_lookup_view(p,v->name,&visible);
  Type *view=t;
  if(prior==v){
    if(!visible)visible=v->type;
    if(!fe_types_compatible(visible,t,false)){
      fe_semantic_error(loc,"conflicting declaration of '%s'",v->name);
      view=visible;
    }else view=fe_composite_types(visible,t);
  }
  Binding *b=bind_var(p,v);
  b->declaration_type=view==v->type?NULL:view;
}
static Var *type_alias(Parser *p,const char *name,Type *t,SrcLoc loc) {
  Binding *b=find(&p->scope->names,name);
  if(b && b->var->kind==V_TYPEDEF){
    if(!fe_types_identical(t,b->var->type)||p_is_vm(t))
      fe_semantic_error(loc,"redefinition of typedef '%s'",name);
    return b->var;
  }
  Var *v=variable(V_TYPEDEF,name,t,loc); p_bind(p,v);return v;
}
static Tok ident(Parser *p) {
  Tok t=p_next(p); if (t.kind!=T_IDENT) fe_error(t.loc,"expected identifier, got '%s'",t.text); return t;
}
static Label *new_label(Parser *p,Tok t,bool local) {
  p_check_c23_identifier(p,t);
  Context *c=p->scope->ctx;
  Label *l=parse_alloc(c,sizeof(*l));
  *l=(Label){.name=t.text,.key=t.text,.loc=t.loc,.local=local,.next=c->labels};
  if(local){
    /* C identifiers cannot collide with this generated name. Retain the
       source spelling separately for diagnostics and asm-goto operands. */
    size_t n=strlen(t.text)+50;char *key=fe_ast_alloc(n);
    snprintf(key,n,".c23.local_label.%u.%s",c->unique++,t.text);l->key=key;
    l->scope_next=p->scope->labels;p->scope->labels=l;
  }
  return c->labels=l;
}
static Label *find_label(Parser *p,Tok t) {
  for(Scope *s=p->scope;s;s=s->parent){
    for(Label *l=s->labels;l;l=l->scope_next)if(!strcmp(l->name,t.text))return l;
    if(s->function_entry)break;
  }
  for(Label *l=p->scope->ctx->labels;l;l=l->next)
    if(!l->local&&!strcmp(l->name,t.text))return l;
  return NULL;
}
static Label *label(Parser *p,Tok t){
  Label *l=find_label(p,t);
  return l?l:new_label(p,t,false);
}
const char *p_use_label(Parser *p,Tok name) {
  if(!p->function)fe_error(name.loc,"label reference outside function");
  Label *l=label(p,name);l->addressed=true;return l->key;
}
static const char *jump_label(Parser *p,Tok name,SrcLoc at){
  Label *l=label(p,name);Jump *j=parse_alloc(p->scope->ctx,sizeof(*j));
  *j=(Jump){.origin=p->scope->vm,.expr=p->scope->ctx->stmt_expr,.loc=at,.next=l->uses};l->uses=j;
  return l->key;
}
static void local_labels(Parser *p){
  while(fe_eq(p_peek(p),"__label__")){
    Tok kw=p_next(p);
    if(!p->options||!p->options->gnu)fe_error(kw.loc,"local label declarations require GNU mode");
    p_pedantic(p,kw.loc,"ISO C forbids label declarations");
    do{
      Tok t=ident(p);
      for(Label *l=p->scope->labels;l;l=l->scope_next)
        if(!strcmp(l->name,t.text))fe_error(t.loc,"duplicate local label declaration '%s'",t.text);
      new_label(p,t,true);
    }while(p_accept(p,","));
    p_expect(p,";");
  }
}
/* Branches may leave any number of VM declarations but cannot enter their
 * scope from outside. Scopes share chain prefixes, so sibling blocks at the
 * same nesting depth remain distinguishable. */
static bool can_jump(VM *from,VM *to) {
  while (from && from!=to) from=from->previous;
  return from==to;
}
struct InlineStorage { Var *function;SrcLoc loc;const char *name;InlineStorage *next; };
void p_record_inline_storage(Parser *p,Type *type,SrcLoc loc,const char *name){
  Var *fn=p->function;
  if(!fn||fn->internal||!fn->inline_definition||fn->inline_def_gnu||fn->inline_file_external)return;
  for(;type->kind==TY_ARRAY&&!type->is_const;type=type->base){}
  if(type->is_const)return;
  InlineStorage *item=parse_alloc(p->scope->ctx,sizeof(*item));
  Context *ctx=p->scope->ctx;
  *item=(InlineStorage){fn,loc,name,ctx->inline_storage};ctx->inline_storage=item;
}
static void check_inline_storage(Parser *p){
  const FeOptions *o=p->options;
  /* A later extern or non-inline declaration can make this an external
     definition. Diagnose only after determining its linkage for the TU. */
  for(InlineStorage *item=p->scope->ctx->inline_storage;item;item=item->next){
    Var *fn=item->function;
    if(!fn->inline_only||fn->inline_def_gnu)continue;
    const char *object=item->name?item->name:"compound literal";
    if(o&&(o->pedantic_errors||(o->werror&&!o->quiet)))
      fe_semantic_error(item->loc,"'%s' is static but declared in inline function '%s' which is not static",object,fn->name);
    else fe_warn(item->loc,"'%s' is static but declared in inline function '%s' which is not static",object,fn->name);
  }
}
static bool is_assert(Parser *p) {
  return fe_eq(p_peek(p),"static_assert") || fe_eq(p_peek(p),"_Static_assert");
}
void p_static_assertion(Parser *p) {
  SrcLoc loc=p_next(p).loc; p_expect(p,"("); Expr *e=p_assignment(p);
  const char *msg=NULL;
  if (p_accept(p,",")) {
    Tok t=p_next(p);
    if (t.kind!=T_STRING) fe_error(t.loc,"static assertion message must be a string literal");
    msg=t.text; while (p_peek(p).kind==T_STRING) p_next(p);
  } else if(!p->extension_expression)
    fe_c23_extension(p->options,loc,"omitting the string in 'static_assert'");
  p_expect(p,")"); p_expect(p,";");
  if(!fe_is_integer(e->type))fe_semantic_error(e->loc,"static assertion expression is not an integer");
  else if(!p_const_truth(p,e)){
    if(msg)fe_semantic_error(loc,"static assertion failed: %s",msg);
    else fe_semantic_error(loc,"static assertion failed");
  }
}
static Stmt *block(Parser *p,bool new_scope);
/* A legacy identifier list carries declaration order separately from the
   parameter declaration list. Neither order may change at the ABI boundary. */
static void old_parameters(Parser *p,Type *t){
  p_enter(p);
  while(!fe_eq(p_peek(p),"{")){
    if(!p_is_type(p))fe_error(p_peek(p).loc,"parameter identifier list requires a function definition");
    SrcLoc start=p_peek(p).loc;unsigned sc=0;Type *base=p_typespec(p,&sc);
    if(sc&~SC_REGISTER)fe_error(start,"invalid storage class for old-style parameter");
    do{
      const char *name=NULL;
      Type *declared=p_parameter_declarator(p,base,&name,false,NULL);
      Var *param=t->params;
      while(param&&strcmp(param->name,name))param=param->next;
      if(!param)fe_error(start,"declaration for unlisted parameter '%s'",name);
      if(param->type)fe_error(start,"duplicate declaration of parameter '%s'",name);
      if(declared->kind==TY_VOID||(declared->kind==TY_FN&&declared->old_style))
        fe_error(start,"invalid type for old-style parameter '%s'",name);
      if(declared->kind==TY_POSIT||fe_posit_signature(declared))
        fe_error(start,"posit functions require a fixed prototype");
      param->type=fe_adjust_parameter(declared);
      if(declared!=param->type)fe_var_rare_ensure(param)->declared_param_type=declared;
      if(param->type->incomplete)fe_error(start,"incomplete type for old-style parameter '%s'",name);
      p_bind(p,param);
    }while(p_accept(p,","));
    p_expect(p,";");
  }
  for(Var *param=t->params;param;param=param->next){
    if(param->type)continue;
    if(!p->options || p->options->standard_year>=1999)
      fe_error(param->loc,"missing declaration of parameter '%s'",param->name);
    const FeOptions *o=p->options;
    if(o->warn_missing_param_type>0||(!o->warn_missing_param_type&&o->wextra))
      fe_group_warn(param->loc,o->missing_param_type_severity,
                    "type of '%s' defaults to 'int' [-Wmissing-parameter-type]",param->name);
    param->type=fe_integer(32,false,3);
  }
  p_leave(p);
}
static void old_style_definition_diagnostic(Parser *p,SrcLoc loc) {
  const FeOptions *o=p->options;
  if(!o||o->warn_old_style_definition<0||(!o->warn_old_style_definition&&!o->c23))return;
  int severity=o->old_style_severity;
  bool promoted=severity>0 || (!severity && o->werror);
  if(!severity&&o->c23&&o->pedantic_errors)severity=1;
  fe_group_warn(loc,severity,"old-style function definition [%s]",
                promoted?"-Werror=old-style-definition":"-Wold-style-definition");
}
static bool ms_entry_source_scalar(Type *t,bool result){
  if(t->kind==TY_VECTOR)return t->size==16||(!result&&(t->size==32||t->size==64));
  if(t->kind==TY_VOID)return result;
  if(t->kind==TY_PTR)return t->size==8;
  if(t->kind==TY_FLOAT)return (t->bits==32&&t->size==4)||(t->bits==64&&t->size==8);
  if(fe_is_bool(t))return t->size==1;
  if(t->kind==TY_INT&&!t->rank)return false; /* _BitInt ABI is not verified. */
  return fe_is_integer(t)&&t->bits==8*t->size&&
    (t->size==1||t->size==2||t->size==4||t->size==8);
}
static void function_body(Parser *p,Var *v,Type *t,SrcLoc loc) {
  if(t->ms_abi){
    if(!t->prototype||t->old_style||t->vararg||fe_var_lexical_owner(v))
      fe_error(loc,"ms_abi definition requires a non-variadic fixed prototype");
    if(t->base->kind==TY_VECTOR&&t->base->size>16)
      fe_error(loc,"wide ms_abi vector return ABI differs between GCC and Clang");
    if(!ms_entry_source_scalar(t->base,true))
      fe_error(loc,"ms_abi definition requires a scalar or void result");
    unsigned n=0;
    for(Var *v=t->params;v;v=v->next)
      if(++n>64||!ms_entry_source_scalar(v->type,false))
        fe_error(v->loc,"ms_abi definition supports at most 64 scalar parameters");
  }
  if (v->body) fe_error(loc,"redefinition of function '%s'",v->name);
  if(t->prototype_vla_star)
    fe_semantic_error(loc,"array [*] is only allowed in function prototype scope");
  t=fe_function_effects(t,v->type->fn_effects);
  if(!t->old_style||!v->type->prototype)v->type=t;
  Var *caller=p->function;
  if(t!=v->type)fe_var_rare_ensure(v)->definition_type=t;
  v->defined=true;v->external=false;p->function=v;
  Context *c=p->scope->ctx;
  Label *outer_labels=c->labels; Jump *outer_indirect=c->indirect;
  Switch *outer_switch=c->sw; NamedControl *outer_named=c->named;
  ExprScope *outer_stmt_expr=c->stmt_expr;
  unsigned outer_loops=c->loop_depth;
  c->labels=NULL;c->indirect=NULL;c->sw=NULL;c->named=NULL;c->stmt_expr=NULL;c->loop_depth=0;
  p_enter(p);p->scope->function_entry=true;p->scope->vm=NULL;
  for (Var *param=t->params;param;param=param->next) {
    param->local=true;param->lexical_owner=v;
    param->unused_check=FE_UNUSED_PARAMETER;
    if (param->name) p_bind(p,param);
  }
  unsigned nodiscard_start=p->nodiscard_calls;
  v->body=block(p,false);
  if(p->nodiscard_calls!=nodiscard_start)fe_attr_discarded(p,v->body);
  for (Label *l=c->labels;l;l=l->next) {
    if ((l->uses||l->addressed)&&!l->defined) fe_error(l->loc,"reference to undefined label '%s'",l->name);
    if(l->addressed){
      l->definition->address_taken=true;
      for(Jump *j=c->indirect;j;j=j->next){
        /* Opaque target values cannot choose a stack restoration mark.
           Restrict a computed branch to labels in the same VM region. */
        if(l->target!=j->origin)fe_error(j->loc,"computed goto can cross a variably modified scope or cleanup declaration");
        ExprScope *e=j->expr;
        while(e&&e!=l->expr)e=e->previous;
        if(e!=l->expr)fe_error(j->loc,"computed goto can enter a statement expression");
      }
    }
    if(!l->uses && !l->addressed && !l->named_used && !(l->attrs && l->attrs->maybe_unused) && fe_attr_enabled(p->options,FE_UNUSED_LABEL))
      fe_warn(l->loc,"unused label '%s'",l->name);
    for (Jump *j=l->uses;j;j=j->next){
      if(!can_jump(j->origin,l->target))
        fe_semantic_error(j->loc,"jump to '%s' enters scope of a variably modified identifier or cleanup declaration",l->name);
      ExprScope *e=j->expr;
      while(e&&e!=l->expr)e=e->previous;
      if(e!=l->expr)fe_error(j->loc,"goto '%s' enters a statement expression",l->name);
    }
  }
  p_leave(p);
  c->labels=outer_labels;c->indirect=outer_indirect;c->sw=outer_switch;
  c->named=outer_named;c->stmt_expr=outer_stmt_expr;c->loop_depth=outer_loops;
  p->function=caller;
}
/* C23 reserves the new name within its own initializer; unlike GNU
 * __auto_type, it must not resolve an outer object of the same name.
 * Keep the pending binding scoped even inside GNU statement expressions. */
static Expr *infer_object(Parser *p,Type *placeholder,Type **result,const char *name,
                          bool standard) {
  p_expect(p,"=");
  Var pending={.kind=V_AUTO_PENDING,.name=name};
  Var *old=p->scope->pending_auto;
  if(standard){
    p->scope->pending_auto=&pending;
    ++p->auto_initializer_depth;
  }
  Expr *e=p_value(p_assignment(p)); Type *t=e->type;
  if(standard){
    --p->auto_initializer_depth;
    p->scope->pending_auto=old;
  }
  if (t->kind==TY_VOID || t->incomplete) fe_error(e->loc,"inferred object has incomplete type");
  Type *u=fe_ast_alloc(sizeof(*u)); *u=*t;
  u->is_const=placeholder->is_const; u->is_volatile=placeholder->is_volatile;
  u->is_atomic=placeholder->is_atomic; u->is_restrict=false;
  u->address_space=placeholder->address_space;
  if(placeholder->is_restrict)u=fe_restrict_type(u,e->loc,NULL);
  /* Alignment specifiers and attributes on the auto/typeof declaration
     apply to the deduced object after its type is known. */
  u=fe_reapply_decl_attrs(u,placeholder);
  *result=u; return p_convert(e,u);
}
/* GNU cleanup behaves as a call with &object at lifetime exit. Keep the
   resolved declaration (not just the spelling) so shadows don't retarget it. */
static void bind_cleanup(Parser *p,Var *v,unsigned sc){
  const FeAttrs *va=fe_var_attrs(v);
  if(!va||!va->has_cleanup||!va->diag||!va->diag->cleanup.text)return;
  Tok a=va->diag->cleanup;
  if(sc&SC_REGISTER)fe_error(a.loc,"address of register variable '%s' requested by cleanup",v->name);
  Var *fn=p_lookup(p,a.text);
  if(!fn||fn->kind!=V_FUNCTION)fe_error(a.loc,"cleanup argument '%s' is not a function",a.text);
  Type *ft=fn->type;
  if(!ft->prototype||ft->vararg||!ft->params||ft->params->next||ft->params->type->kind!=TY_PTR)
    fe_error(a.loc,"cleanup function must have a prototype with one pointer parameter");
  if(ft->base->kind==TY_STRUCT||ft->base->kind==TY_UNION||ft->base->kind==TY_COMPLEX)
    fe_error(a.loc,"aggregate or complex cleanup result is not supported");
  Type *dst=ft->params->type->base,*src=v->type;
  if(dst->kind!=TY_VOID&&!fe_types_compatible(src,dst,true))
    fe_error(a.loc,"cleanup function '%s' has incompatible pointer parameter for '%s'",fn->name,v->name);
  if((src->is_const&&!dst->is_const)||(src->is_volatile&&!dst->is_volatile)||(src->is_atomic&&!dst->is_atomic))
    fe_warn(a.loc,"cleanup function '%s' discards qualifiers from '%s'",fn->name,v->name);
  fn->referenced=true;v->referenced=true;fe_var_rare_ensure(v)->cleanup_fn=fn;
  VM *entry=parse_alloc(p->scope->ctx,sizeof(*entry));entry->previous=p->scope->vm;p->scope->vm=entry;
}
static void init_object(Parser *p,Var *v) {
  if (v->initializer) fe_error(v->loc,"duplicate initializer for '%s'",v->name);
  if(v->is_constexpr){++p->constexpr_initializer_depth;v->checking_constexpr_initializer=true;}
  v->initializer=p_object_initializer(p,v);
  if(v->is_constexpr){--p->constexpr_initializer_depth;v->checking_constexpr_initializer=false;}
  if (v->type->kind==TY_ARRAY && v->type->incomplete)
    v->type=v->initializer->type;
}
/* glibc's redirection macros concatenate a prefix and an ABI-specific
 * assembler name. Let the normal expression parser do literal decoding. */
static const char *asm_label(Parser *p) {
  if (!p_accept(p,"__asm__") && !p_accept(p,"__asm") &&
      !(fe_bare_asm(p->options) && p_accept(p,"asm"))) return NULL;
  p_expect(p,"("); Tok tok=p_peek(p);
  if (tok.kind!=T_STRING || tok.text[0]!='"') fe_error(tok.loc,"assembler name requires an ordinary string literal");
  Expr *e=p_assignment(p); p_expect(p,")");
  if (e->kind!=X_STRING || !e->len || e->len!=strlen(e->str_bytes)+1 || e->len==1)
    fe_error(tok.loc,"invalid assembler label string");
  return e->str_bytes;
}
static void set_asm_name(Var *v,const char *label,SrcLoc loc) {
  if (!label) return;
  const char *prev=fe_var_asm_name(v);
  if (prev && strcmp(prev,label)) fe_error(loc,"conflicting assembler labels for '%s'",v->name);
  fe_var_rare_ensure(v)->asm_name=label;
}
static void merge_link_attrs(Var *v,FeAttrs *attrs) {
  if(attrs)fe_attr_merge(&fe_var_rare_ensure(v)->attrs,attrs);
  const FeAttrs *va=fe_var_attrs(v);
  if(!va)return;
  if(va->weak && v->internal)fe_error(va->loc,"weak declaration '%s' must have external linkage",v->name);
  if(va->alias&&(fe_var_body(v)||fe_var_initializer(v)))
    fe_error(va->loc,"'%s' cannot have both a definition and an alias target",v->name);
}
static void bind_global_rsp(Parser *p,const char *name,Type *t,FeAttrs *attrs,SrcLoc loc){
  fe_attr_validate(p,attrs,ATTR_OBJECT);
  if(attrs&&(attrs->section||attrs->used||attrs->retain||attrs->weak||attrs->alias))
    fe_error(loc,"linkage attributes cannot apply to a reserved stack register");
  if(t->is_atomic || (t->kind!=TY_PTR && (t->kind!=TY_INT || t->bits!=64 || !t->uns)))
    fe_error(loc,"reserved stack register requires a 64-bit unsigned integer or pointer");
  if(fe_eq(p_peek(p),"="))fe_error(loc,"cannot initialize a reserved stack register");
  Binding *old=find(&root(p)->names,name);
  if(old){
    if(old->var->kind!=V_GLOBAL_RSP || !fe_types_compatible(old->var->type,t,false))
      fe_error(loc,"conflicting declaration of reserved stack register '%s'",name);
    return;
  }
  if(find(&p->scope->ctx->linkage,name))
    fe_error(loc,"reserved stack register '%s' conflicts with an ELF symbol",name);
  Var *v=variable(V_GLOBAL_RSP,name,t,loc);fe_var_rare_ensure(v)->register_name="rsp";
  if(attrs)fe_attr_merge(&fe_var_rare_ensure(v)->attrs,attrs);
  p_bind(p,v);
  /* Keep same-TU conflicting extern declarations visible to global(), but
     deliberately do not append any relocatable symbol or static storage. */
  bind(p->scope->ctx,&p->scope->ctx->linkage,name)->var=v;
}
/* Once an inferred declarator has a constraint error, do not bind any
   guessed type. Synchronize at a declaration end, respecting initializer
   delimiters; a bare invalid body may end without a semicolon. */
static void skip_bad_auto_declaration(Parser *p,bool bare_body) {
  unsigned depth=0;
  for(;;){
    Tok t=p_peek(p);
    if(t.kind==T_EOF||(!depth&&fe_eq(t,"}")))return;
    if(!depth&&p_accept(p,";"))return;
    p_next(p);
    if(fe_eq(t,"{")||fe_eq(t,"(")||fe_eq(t,"["))++depth;
    else if((fe_eq(t,"}")||fe_eq(t,")")||fe_eq(t,"]"))&&depth) {
      --depth;
      if(!depth&&bare_body){p_accept(p,";");return;}
    }
  }
}
typedef struct {
  Var *object;
  unsigned count;
  bool separator,initialized;
} SelectionDeclaration;
static Stmt *declaration_body(Parser *p,bool file,SelectionDeclaration *selection) {
  unsigned char x64_isa=file?p_peek(p).x64_isa:0;
  Tok begin=p_peek(p);
  /* File declarations attach directly to the globals list. Only a parse
     observer consumes their otherwise empty statement groups. */
  Stmt *out=!file || (p->options && p->options->parse_observe) ? statement(S_BLOCK,begin.loc) : NULL;
  Stmt **tail=out?&out->body:NULL;
  if (is_assert(p)) { p_static_assertion(p); return out; }
  /* C90 permits a function definition without declaration-specifiers. Only
     synthesize the return type here, never in the general type-name parser:
     casts, prototype operands and modern dialects still need real types. */
  const FeOptions *o=p->options;
  bool implicit_result=file && o && o->standard_year<1999 &&
    p->pos+1<p->len && fe_eq(p->toks[p->pos+1],"(") && p_legacy_identifier(p,begin);
  unsigned sc=0; FeAttrs *leading=NULL;
  Type *base=implicit_result?fe_integer(32,false,3):p_typespec_attrs(p,&sc,&leading);
  if (p_accept(p,";")) {
    if(selection)selection->separator=true;
    fe_attr_validate(p,leading,ATTR_TYPE_ONLY);
    if(sc&SC_CONSTEXPR)fe_semantic_error(begin.loc,"'constexpr' in empty declaration");
    else if(sc&SC_INFER)fe_semantic_error(begin.loc,"'auto' in empty declaration");
    return out;
  }
  Tok name_token=p_peek(p);
  if(selection&&fe_eq(name_token,")")){
    fe_semantic_error(name_token.loc,"expected identifier in selection declaration");
    return out;
  }
  /* A second boolean type keyword is often a legacy typedef or object
     name. Recover at the end of the declaration without inventing a name. */
  bool c23=!p->options || p->options->c23;
  bool underscored=fe_eq(name_token,"_Bool");
  if((underscored || (c23 && fe_eq(name_token,"bool"))) &&
     p->pos+1<p->len && fe_eq(p->toks[p->pos+1],";")) {
    if(base->kind==TY_ENUM)
      fe_semantic_error(name_token.loc,"expected ';', identifier or '(' before '%s'",name_token.text);
    else {
      fe_semantic_error(name_token.loc,(sc&SC_TYPEDEF)?"'%s' cannot be defined via 'typedef'":
                        "'%s' cannot be used here",name_token.text);
      fe_note(name_token.loc,"'%s' is a keyword with '-std=%s' onwards",name_token.text,
              underscored?"c99":"c23");
    }
    fe_warn(name_token.loc,"useless type name in empty declaration");
    p_next(p);p_expect(p,";");
    return out;
  }
  bool constexpr_extern=(sc&(SC_CONSTEXPR|SC_EXTERN))==(SC_CONSTEXPR|SC_EXTERN);
  if(sc&SC_CONSTEXPR){
    /* Combination errors were emitted while reading the specifiers. Use
       ordinary object/typedef recovery so TLS and linkage do not cascade. */
    sc&=~SC_TLS;
    if(sc&(SC_EXTERN|SC_TYPEDEF))sc&=~SC_CONSTEXPR;
  }
  bool first=true;
  do {
    const char *name=NULL; Tok decl=p_peek(p);SrcLoc loc=decl.loc;
    FeAttrs *attrs=NULL;fe_attr_merge(&attrs,leading);
    Type *t=p_named_declarator(p,base,&name,sc,&attrs);
    if (!name) fe_error(loc,"missing declarator name");
    if(t->address_space&&!(sc&SC_TYPEDEF))
      fe_error(loc,"x86 named address space object declarations are unsupported; use a pointer to qualified storage");
    if(implicit_result){
      if(t->kind!=TY_FN || (!t->old_style&&!fe_eq(p_peek(p),"{")))
        fe_error(loc,"omitted declaration specifiers require a function definition");
      if(o->warn_implicit_int>0)
        fe_group_warn(loc,o->implicit_int_severity,"return type defaults to 'int' [-Wimplicit-int]");
      else if(o->warn_return_type>0||(!o->warn_return_type&&o->wall))
        fe_group_warn(loc,o->return_type_severity,"return type defaults to 'int' [-Wreturn-type]");
    }
    if(selection)++selection->count;
    if(file&&(sc&SC_AUTO)&&!(sc&SC_INFER)){
      fe_semantic_error(loc,"file-scope declaration of '%s' specifies 'auto'",name);
      sc&=~SC_AUTO;
    }
    if((sc&SC_CONSTEXPR)&&t->kind==TY_FN){
      fe_semantic_error(loc,"'constexpr' requires an initialized data declaration");
      sc&=~SC_CONSTEXPR;
    }
    if((sc&SC_CONSTEXPR)&&fe_eq(p_peek(p),"{")){
      fe_semantic_error(loc,"'constexpr' requires an initialized data declaration");
      /* An object declaration without '=' cannot own a body. Consume its
         balanced braces to continue at the next external declaration. */
      unsigned depth=0;
      do {
        Tok bad=p_next(p);
        if(bad.kind==T_EOF)fe_error(loc,"unterminated invalid object declaration");
        if(fe_eq(bad,"{"))++depth;
        else if(fe_eq(bad,"}"))--depth;
      }while(depth);
      p_accept(p,";");
      return out;
    }
    const char *asm_name=asm_label(p),*register_name=NULL;
    if(aircc_posit_runtime_name(name)||aircc_posit_runtime_name(asm_name)||
       (attrs&&aircc_posit_runtime_name(attrs->alias)))
      fe_error(loc,"symbol is reserved for the AIRcc posit runtime");
    if(sc&SC_REGISTER){
      if(t->kind==TY_FN||(sc&(SC_STATIC|SC_EXTERN|SC_TLS|SC_TYPEDEF)))
        fe_error(loc,"invalid register storage class");
      if(file&&!asm_name)fe_error(loc,"a file-scope register variable requires a GNU fixed register");
      if(asm_name){
        if(sc&SC_CONSTEXPR)fe_error(loc,"constexpr object cannot use a fixed register");
        if(!p->options||!p->options->gnu)fe_error(loc,"fixed register variables require GNU mode");
        if(file){
          p_pedantic(p,loc,"ISO C does not support global register variables");
          if(strcmp(asm_name,"rsp"))
            fe_error(loc,"unsupported global register '%s'; only the reserved x86-64 stack pointer rsp is supported",asm_name);
        }else {
          if(!fe_asm_valid_gpr(asm_name))fe_error(loc,"unsupported fixed local register '%s'",asm_name);
          if(t->kind!=TY_PTR&&(!fe_is_integer(t)||t->bits>64))
            fe_error(loc,"native fixed register variables require a GPR-sized integer or pointer");
        }
        register_name=asm_name;asm_name=NULL;
        t=p_post_attributes(p,t,&attrs);
      }
    }else if(asm_name){
      if((sc&SC_TYPEDEF)||(!file&&!(sc&(SC_STATIC|SC_EXTERN))&&t->kind!=TY_FN))
        fe_error(loc,"assembler name on a local automatic object requires register storage");
      t=p_post_attributes(p,t,&attrs);
    }
    if(sc&SC_TLS){
      if(t->kind==TY_FN || (sc&(SC_TYPEDEF|SC_CONSTEXPR)))
        fe_error(loc,"thread-local storage class requires an object declaration");
      if(!file && !(sc&(SC_STATIC|SC_EXTERN)))
        fe_error(loc,"block-scope thread-local storage requires static or extern");
    }
    Expr *inferred=NULL;
    if (sc&SC_INFER) {
      bool standard=p->options&&p->options->c23&&!(sc&SC_GNU_AUTO);
      if(fe_eq(p_peek(p),"=")&&p->pos+1<p->len&&fe_eq(p->toks[p->pos+1],"{")){
        fe_semantic_error(loc,"expected expression, not a braced initializer for type inference");
        skip_bad_auto_declaration(p,false);return out;
      }
      /* Attributes/alignas wrap the void placeholder in a fresh Type node,
         while pointer, array, or function declarators change its kind. */
      if(!first||t->kind!=TY_VOID||(sc&SC_TYPEDEF)||((sc&SC_EXTERN)&&(!standard||!file))){
        fe_semantic_error(loc,"type inference requires a plain identifier declarator");
        skip_bad_auto_declaration(p,fe_eq(p_peek(p),"{"));return out;
      }
      if(!fe_eq(p_peek(p),"=")){
        fe_semantic_error(loc,"'auto' requires an initialized data declaration");
        skip_bad_auto_declaration(p,fe_eq(p_peek(p),"{"));return out;
      }
      Binding *prior=standard?find(&p->scope->names,name):NULL;
      if(prior){
        fe_semantic_error(loc,"underspecified declaration of '%s', which is already declared in this scope",name);
        Var *old=prior->var;
        if(!file&&old->kind==V_OBJECT&&!old->local&&!old->block_static)
          fe_semantic_error(loc,"declaration of '%s' with no linkage follows extern declaration",name);
        skip_bad_auto_declaration(p,false);return out;
      }
      inferred=infer_object(p,t,&t,name,standard);
    }
    if(sc&SC_CONSTEXPR){
      p_constexpr_qualifiers(t,loc);
      if(p_is_vm(t))fe_semantic_error(loc,"'constexpr' object has variably modified type");
      t=fe_constexpr_object_type(t);
    }
    if (p_is_vm(t)) {
      if (file || (sc&SC_EXTERN) || (!(sc&SC_TYPEDEF) && t->kind==TY_ARRAY && (sc&(SC_STATIC|SC_TLS))))
        fe_error(loc,"variably modified declaration '%s' has invalid scope or storage",name);
      VM *vm=parse_alloc(p->scope->ctx,sizeof(*vm)); vm->previous=p->scope->vm; p->scope->vm=vm;
    }
    if(t->kind==TY_POSIT&&!(sc&SC_TYPEDEF)&&
       (file||(sc&(SC_STATIC|SC_EXTERN|SC_TLS|SC_CONSTEXPR))||t->is_atomic||(attrs&&attrs->has_cleanup)))
      fe_error(loc,"posit objects require non-atomic automatic storage in this experiment");
    if(file && register_name){
      bind_global_rsp(p,name,t,attrs,loc);
    }else if (sc&SC_TYPEDEF) {
      if(t->kind==TY_FN&&t->old_style)
        fe_error(loc,"parameter names (without types) in function declaration");
      fe_attr_validate(p,attrs,ATTR_TYPEDEF);
      Var *alias=type_alias(p,name,t,loc);if(attrs)fe_attr_merge(&fe_var_rare_ensure(alias)->attrs,attrs);
      if (p_is_vm(t)) {
        /* Typedef formation evaluates variable bounds once even if the
         * declared type is subsequently used for multiple objects. */
        alias->local=true; Stmt *item=statement(S_DECL,loc); item->var=alias;
        *tail=item; tail=&item->next;
      }
    } else if (t->kind==TY_FN) {
      if(fe_posit_signature(t)&&(!file||!(sc&SC_STATIC)||!t->prototype||t->vararg||t->old_style||
          t->ms_abi||t->explicit_x64_abi||asm_name||
          (attrs&&(attrs->alias||attrs->weak||attrs->retain||attrs->visibility))))
        fe_error(loc,"posit functions require a static, fixed SysV prototype and no ABI or linkage override");
      if(!file&&fe_eq(p_peek(p),"{")){
        if(!p->function||!p->options||!p->options->gnu)
          fe_error(loc,"nested function definitions require GNU C mode");
        p_pedantic(p,loc,"ISO C forbids nested functions");
        if(!first||(sc&~(SC_AUTO|SC_INLINE))||asm_name||t->ms_abi||!t->prototype||t->vararg||t->old_style)
          fe_error(loc,"nested functions require a directly callable non-variadic prototype");
        if(p_is_vm(t->base)){
          /* GNU constructs the return type in the declaring function,
             even if the nested body never runs. */
          Var *capture=variable(V_TYPEDEF,name,t->base,loc);
          capture->local=true;
          Stmt *init=statement(S_DECL,loc);init->var=capture;out->body=init;
        }
        for(Var *param=t->params;param;param=param->next)
          if(p_is_vm(fe_var_declared_param_type(param)))
            fe_error(param->loc,"variably modified nested function parameters are not supported");
        fe_attr_validate(p,attrs,ATTR_FUNCTION);
        if(attrs&&(attrs->alias||attrs->weak||attrs->used||attrs->retain||attrs->section||
                   attrs->visibility||attrs->always_inline||attrs->ctor_priority||attrs->dtor_priority))
          fe_error(loc,"linkage or always-inline attributes on a nested function are not supported");
        Var *v=variable(V_FUNCTION,name,t,loc);
        v->internal=true;v->x64_isa=p->function->x64_isa;
        size_t len=strlen(name)+64;
        char *symbol=fe_ast_alloc(len);
        snprintf(symbol,len,".c23.nested.%u.%s",p->scope->ctx->unique++,name);
        FeVarRare *vr=fe_var_rare_ensure(v);
        vr->nested_owner=p->function;vr->asm_name=symbol;vr->attrs=attrs;
        p->function->has_nested=true;
        p_bind(p,v);append_global(p,v);
        function_body(p,v,t,loc);
        return out;
      }
      if(!file&&(sc&SC_AUTO))
        fe_error(loc,"forward declarations of nested functions are not supported");
      if(t->old_style){
        if(!file||!first||fe_eq(p_peek(p),";")||fe_eq(p_peek(p),","))
          fe_error(loc,"parameter names (without types) in function declaration");
        old_style_definition_diagnostic(p,loc);
        old_parameters(p,t);
      }else if(!t->prototype&&fe_eq(p_peek(p),"{")){
        Type *definition=fe_ast_alloc(sizeof(*definition));
        *definition=*t;definition->old_style=true;t=definition;
        old_style_definition_diagnostic(p,loc);
      }
      Binding *prior=file?find(&root(p)->names,name):NULL;
      bool definition=fe_eq(p_peek(p),"{");
      /* A rejected declaration does not replace the previous function's
         type or attributes, and need not stop unrelated diagnostics. */
      if(prior&&prior->var->kind==V_FUNCTION&&!definition&&
         !fe_types_compatible(prior->var->type,t,false)){
        fe_semantic_error(loc,"conflicting types for '%s'",name);
        fe_note(prior->var->loc,"previous declaration of '%s'",name);
        first=false;
        continue;
      }
      if(definition&&p->options&&!(sc&SC_STATIC)&&strcmp(name,"main")) {
        bool declared=prior && prior->var->kind==V_FUNCTION;
        if(p->options->warn_missing_prototypes&&(!declared||!prior->var->type->prototype))
          fe_warn(loc,"no previous prototype for '%s' [-Wmissing-prototypes]",name);
        else if(p->options->warn_missing_declarations&&!declared)
          fe_warn(loc,"no previous declaration for '%s' [-Wmissing-declarations]",name);
      }
      fe_attr_validate(p,attrs,ATTR_FUNCTION);
      if(attrs&&attrs->nodiscard&&t->base->kind==TY_VOID&&(!p->options||!p->options->no_attributes))
        fe_warn(attrs->diag?attrs->diag->nodiscard_at:attrs->loc,"'nodiscard' attribute applied to '%s' with void return type [-Wattributes]",name);
      if(attrs&&attrs->alias&&!file)fe_error(attrs->loc,"alias declarations require file scope");
      if(attrs&&(attrs->ctor_priority||attrs->dtor_priority)){
        if(!file)fe_error(attrs->loc,"constructor and destructor attributes require file scope");
        if(t->base->kind!=TY_VOID||t->params||t->vararg)
          fe_error(attrs->loc,"constructor and destructor require a void function with no arguments");
      }
      Var *v=global(p,V_FUNCTION,name,t,loc,sc); set_asm_name(v,asm_name,loc);
      v->inline_hint|=!!(sc&SC_INLINE);
      v->x64_isa|=x64_isa;
      if(file&&(!(sc&SC_INLINE)||(sc&SC_EXTERN)))v->inline_file_external=true;
      if(file&&p->options&&p->pragma_xfeatures!=p->options->x64_subfeatures){
        FeAttrs pragma={.loc=loc,.vector_on=p->pragma_xfeatures&~p->options->x64_subfeatures,
          .vector_off=p->options->x64_subfeatures&~p->pragma_xfeatures};
        fe_attr_merge(&fe_var_rare_ensure(v)->attrs,&pragma);
      }
      merge_link_attrs(v,attrs);
      const FeAttrs *target=fe_var_attrs(v);
      if(target)v->x64_isa=(v->x64_isa&~target->target_off)|target->target_on;
      if (!file) p_bind(p,v);
      if (fe_eq(p_peek(p),"{")) {
        if (!file || !first) fe_error(loc,"function definition not allowed here");
        const FeAttrs *va=fe_var_attrs(v);
        if(va&&va->alias)fe_error(loc,"'%s' cannot have both a definition and an alias target",name);
        bool inl=!!(sc&SC_INLINE),ext=!!(sc&SC_EXTERN);
        bool gnu=(va&&va->gnu_inline)||
          (p->options&&(p->options->gnu89_inline>0||
            (!p->options->gnu89_inline&&p->options->standard_year<1999)));
        if(v->body&&v->inline_def_gnu&&v->inline_definition&&v->inline_def_extern&&
           !v->internal&&!(inl&&gnu&&ext)){
          if(va&&va->always_inline)
            fe_error(loc,"replacement of an always_inline GNU inline body is unsupported");
          /* With no forced inlining, calls may choose the ordinary
             external definition instead of the prior inline-only body. */
          v->body=NULL;v->locals=NULL;
        }
        v->inline_definition=inl;v->inline_def_gnu=gnu;v->inline_def_extern=ext;
        if(target&&(target->vector_on||target->vector_off)){
          const FeOptions *saved=p->options;FeOptions scoped=*saved;
          uint32_t f=(saved->x64_subfeatures&~target->vector_off)|target->vector_on;
          scoped.x64_subfeatures=f;scoped.march_avx=(f>>FE_XF_AVX)&1;
          scoped.march_avx2=(f>>FE_XF_AVX2)&1;scoped.march_avx512=(f>>FE_XF_AVX512F)&1;
          scoped.march_fma=(f>>FE_XF_FMA)&1;scoped.no_sse2=!(f&1);if(f&1)scoped.no_sse=false;
          p->options=&scoped;function_body(p,v,t,loc);p->options=saved;
        }else function_body(p,v,t,loc);
        return out;
      }
    } else {
      fe_attr_validate(p,attrs,ATTR_OBJECT);
      if(attrs&&attrs->has_cleanup&&attrs->diag&&attrs->diag->cleanup.text&&(file||(sc&(SC_STATIC|SC_EXTERN|SC_TLS)))&&(!p->options||!p->options->no_attributes))
        fe_warn(attrs->diag->cleanup.loc,"cleanup attribute ignored for non-automatic object [-Wattributes]");
      if(attrs&&attrs->uninitialized&&(file||(sc&(SC_STATIC|SC_EXTERN|SC_TLS))))
        fe_warn(attrs->loc,"uninitialized attribute ignored for non-automatic object");
      if(attrs&&(attrs->section||attrs->used||attrs->retain||attrs->weak||attrs->alias)&&!file&&!(sc&(SC_STATIC|SC_EXTERN)))
        fe_error(loc,"linkage attributes cannot apply to an automatic object");
      if(attrs&&attrs->alias&&(!file||!(sc&(SC_EXTERN|SC_STATIC))))
        fe_error(loc,"object aliases require file scope and extern or static");
      /* GNU C allows address-only linker symbols with no object extent. */
      if (t->kind==TY_VOID && (!(p->options&&p->options->gnu) || !(sc&SC_EXTERN) ||
          (sc&(SC_TLS|SC_CONSTEXPR)) || inferred || fe_eq(p_peek(p),"=") || (attrs&&attrs->alias)))
        fe_error(loc,"object '%s' has void type",name);
      Binding *prior=(sc&SC_CONSTEXPR)?find(&p->scope->names,name):NULL;
      if(prior){
        fe_semantic_error(loc,"underspecified declaration of '%s', which is already declared in this scope",name);
        /* Parse the initializer with the new type without mutating the
           earlier declaration or generating a second definition. */
        Var *old=prior->var,*recovery=variable(V_OBJECT,name,t,loc);
        if(!file&&old->kind==V_OBJECT&&!old->local&&!old->block_static){
          fe_semantic_error(loc,"declaration of '%s' with no linkage follows extern declaration",name);
          fe_note(old->loc,"previous declaration of '%s'",name);
        }
        recovery->is_constexpr=true;recovery->local=!file;
        prior->var=recovery;
        if(p_accept(p,"="))init_object(p,recovery);
        else fe_semantic_error(loc,"'constexpr' requires an initialized data declaration");
        prior->var=old;
        first=false;
        continue;
      }
      Var *v;
      bool selection_initialized=selection&&(inferred||fe_eq(p_peek(p),"="));
      if (file || (sc&SC_EXTERN)) {
        /* A file-scope constexpr definition has internal linkage. A
           later compatible extern declaration finds the same binding. */
        unsigned link_storage=sc|((file&&(sc&SC_CONSTEXPR))?SC_STATIC:0);
        v=global(p,V_OBJECT,name,t,loc,link_storage); set_asm_name(v,asm_name,loc);
        merge_link_attrs(v,attrs);
        if(!file){
          if(p->options&&p->options->c23&&(t->kind==TY_STRUCT||t->kind==TY_UNION)&&
             !t->incomplete&&!v->type->incomplete)bind_record_extern(p,v,t,loc);
          else p_bind(p,v);
        }
        v->is_constexpr=!!(sc&SC_CONSTEXPR) || v->is_constexpr;
        bool has_init=inferred||p_accept(p,"=");
        if(file&&v->internal){
          if(file_const_type(t)){
            if(has_init||(!v->initializer&&(v->defined||!(sc&SC_EXTERN))))
              record_unused_const(p,v,t,decl);
          }else v->unused_check=FE_UNUSED_VARIABLE;
        }
        /* C23: a file-scope TLS object without extern is a definition, even
           without an initializer. Unlike an ordinary tentative definition it
           must already have a complete composite type, and cannot be repeated. */
        const FeAttrs *va=fe_var_attrs(v);
        bool tls_def=file&&v->tls&&p->options&&p->options->c23&&
          (!(sc&SC_EXTERN)||has_init)&&!(va&&va->alias);
        if(tls_def&&v->defined){
          fe_semantic_error(loc,"redefinition of '%s'",name);
          fe_note(v->rare?v->rare->tls_definition_loc:(SrcLoc){0},"previous definition of '%s'",name);
          if(has_init&&!inferred){
            Var recovery=*v;recovery.initializer=NULL;init_object(p,&recovery);
          }
          first=false;continue;
        }
        if(tls_def){
          fe_var_rare_ensure(v)->tls_definition_loc=loc;
          if(!has_init&&v->type->incomplete){
            if(v->internal&&v->type->kind==TY_ARRAY&&p->options->pedantic_errors)
              fe_semantic_error(loc,"array size missing in '%s'",name);
            else fe_semantic_error(loc,"storage size of '%s' isn't known",name);
          }
        }
        if (has_init) {
          if (!file) fe_error(loc,"block-scope extern object cannot have initializer");
          if(va&&va->alias)fe_error(loc,"'%s' cannot have both a definition and an alias target",name);
          if (inferred) {
            if(sc&SC_EXTERN)fe_warn(loc,"'%s' initialized and declared 'extern'",name);
            v->initializer=inferred;
          } else {
            if(file&&constexpr_extern)fe_warn(loc,"'%s' initialized and declared 'extern'",name);
            init_object(p,v);
          }
          v->defined=true; v->external=false;
        } else if (!(sc&SC_EXTERN)) { v->defined=true; v->external=false; }
      } else {
        v=variable(V_OBJECT,name,t,loc);if(register_name)fe_var_rare_ensure(v)->register_name=register_name;
        p_bind(p,v);set_asm_name(v,asm_name,loc);
        if(attrs)fe_attr_merge(&fe_var_rare_ensure(v)->attrs,attrs);
        v->unused_check=FE_UNUSED_VARIABLE;
        if (sc&SC_STATIC) {
          size_t n=strlen(name)+64; char *symbol=fe_ast_alloc(n);
          snprintf(symbol,n,".c23.static.%u.%s",p->scope->ctx->unique++,name);
          const FeAttrs *va=fe_var_attrs(v);
          if(va&&va->weak)fe_error(loc,"weak declaration '%s' must have external linkage",name);
          v->name=symbol; v->internal=true; v->tls=!!(sc&SC_TLS);
          v->block_static=true; append_global(p,v);
        } else {
          v->auto_zero=p->options&&p->options->auto_var_zero&&!(attrs&&attrs->uninitialized);
          v->local=true;v->lexical_owner=p->function;v->next=p->function->locals;p->function->locals=v;
          bind_cleanup(p,v,sc);
        }
        v->defined=true;
        v->is_constexpr=!!(sc&SC_CONSTEXPR);
        if (inferred) {
          v->initializer=inferred;
          v->inferred_vm=v->local&&p_is_vm(v->type);
        } else if (p_accept(p,"=")) init_object(p,v);
        if (v->local||p_is_vm(v->type)) {
          Stmt *item=statement(S_DECL,loc); item->var=v; *tail=item; tail=&item->next;
        }
        if (v->type->incomplete) fe_error(loc,"object '%s' has incomplete type",name);
        if(sc&(SC_STATIC|SC_TLS))p_record_inline_storage(p,v->type,loc,name);
      }
      if(selection){selection->object=v;selection->initialized=selection_initialized;}
      if (sc&SC_CONSTEXPR) {
        if (!v->initializer) fe_semantic_error(loc,"'constexpr' requires an initialized data declaration");
        else {
          /* Its own initializer cannot refer to this object as an already
             established constant. Install the value only after validation. */
          Expr *value=v->initializer; v->initializer=NULL;
          p_check_constexpr(p,value); v->initializer=value;
        }
      }
    }
    if (fe_eq(p_peek(p),",")&&first&&(sc&SC_CONSTEXPR))
      fe_semantic_error(loc,"'constexpr' requires a single declarator");
    if ((sc&SC_INFER) && fe_eq(p_peek(p),",")){
      fe_semantic_error(loc,"type inference requires a single declarator");
      skip_bad_auto_declaration(p,false);return out;
    }
    first=false;
  } while (p_accept(p,","));
  if(selection)selection->separator=p_accept(p,";");
  else p_expect(p,";");
  return out;
}
static Stmt *parse_declaration(Parser *p,bool file,SelectionDeclaration *selection) {
  /* GNU __extension__ in front of a declaration covers its initializer
     or function body as well as its type specifiers. */
  size_t first=p->pos;
  bool old=p->extension_expression;
  while(p_accept(p,"__extension__"))p->extension_expression=true;
  Stmt *s=declaration_body(p,file,selection);
  p->extension_expression=old;
  if(p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,file?FE_PARSE_FILE_DECL:FE_PARSE_DECL,first,p->pos,s);
  return s;
}
static Stmt *declaration(Parser *p,bool file){return parse_declaration(p,file,NULL);}

static void check_for_init_declarations(Parser *p,SrcLoc at) {
  const FeOptions *o=p->options;
  if(!o||o->quiet||o->standard_year<1999||o->warn_c11_c23<0)return;
  bool pedantic=!o->c23&&(o->warn_pedantic||o->pedantic_errors);
  if(!pedantic&&o->warn_c11_c23==0)return;
  const char *group=o->warn_c11_c23>0?"-Wc11-c23-compat":"-Wpedantic";
  void (*diagnose)(SrcLoc,const char *,...)=
    (pedantic&&o->pedantic_errors)||o->werror?fe_semantic_error:fe_warn;

  /* The scope has just been entered and only the initial declaration has
     been parsed. Inspect its own bindings, not the parent scope, so a
     reference to an existing tag is not mistaken for a declaration. */
  for(unsigned i=0;i<BUCKETS;i++){
    for(Binding *b=first_binding(&p->scope->names,i);b;b=b->next){
      Var *v=b->var;
      if(v->kind!=V_OBJECT)
        diagnose(at,"declaration of non-variable '%s' in 'for' loop initial declaration [%s]",b->name,group);
      else if(v->block_static)
        diagnose(v->loc,"declaration of static variable '%s' in 'for' loop initial declaration [%s]",b->name,group);
      else if(!v->local)
        /* An extern binding can share the Var of an earlier declaration. */
        diagnose(at,"declaration of 'extern' variable '%s' in 'for' loop initial declaration [%s]",b->name,group);
    }
    for(Binding *b=first_binding(&p->scope->tags,i);b;b=b->next){
      const char *kind=b->tag->kind==TY_STRUCT?"struct":b->tag->kind==TY_UNION?"union":"enum";
      diagnose(at,"'%s %s' declared in 'for' loop initial declaration [%s]",kind,b->name,group);
    }
  }
}

static Stmt *block(Parser *p,bool new_scope) {
  size_t first=p->pos;
  SrcLoc loc=p_expect(p,"{").loc;
  if (new_scope) p_enter(p);
  Stmt *b=statement(S_BLOCK,loc); b->lexical_scope=true; Stmt **tail=&b->body;
  local_labels(p);
  while (!p_accept(p,"}")) {
    if (p_peek(p).kind==T_EOF) fe_error(loc,"unterminated compound statement");
    Stmt *s=p_stmt(p); *tail=s; tail=&s->next;
  }
  if (new_scope) p_leave(p);
  if(p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_BLOCK,first,p->pos,b);
  return b;
}
Stmt *p_stmt_expr_block(Parser *p){
  Context *c=p->scope->ctx;ExprScope *scope=parse_alloc(c,sizeof(*scope));
  scope->previous=c->stmt_expr;c->stmt_expr=scope;
  Stmt *s=block(p,true);c->stmt_expr=scope->previous;return s;
}
static Expr *paren_expr(Parser *p) {
  p_expect(p,"("); Expr *e=p_expr(p); p_expect(p,")"); return e;
}
static void selection_declaration_compat(Parser *p,Tok first){
  const FeOptions *o=p->options;
  if(!o||o->warn_c23_c2y<0||p->extension_expression||fe_eq(first,"__extension__"))return;
  const char *message="ISO C does not support if declarations before C2Y";
  if(!o->c2y&&o->pedantic_errors)fe_semantic_error(first.loc,"%s",message);
  else if(o->warn_c23_c2y>0)fe_warn(first.loc,"%s [-Wc23-c2y-compat]",message);
  else if(!o->c2y&&o->warn_pedantic)fe_warn(first.loc,"%s [-Wpedantic]",message);
}
static Expr *selection_test(Parser *p,bool *scoped,Stmt **ini){
  p_expect(p,"(");
  Expr *e;
  if(p_is_type(p)){
    if(!*scoped){p_enter(p);*scoped=true;}
    Tok first=p_peek(p);
    selection_declaration_compat(p,first);
    SelectionDeclaration declaration={0};
    *ini=parse_declaration(p,false,&declaration);
    if(declaration.separator&&!fe_eq(p_peek(p),")")){
      if(!declaration.count)fe_semantic_error(first.loc,"empty declaration in selection condition");
      e=p_expr(p);
    }else{
      Var *v=declaration.object;
      e=fe_ast_alloc(sizeof *e);
      if(declaration.separator){
        fe_semantic_error(p_peek(p).loc,"expected expression after selection declaration");
        v=NULL;
      }else if(declaration.count>1){
        fe_semantic_error(first.loc,"declaration in condition can only declare a single object");
        v=NULL;
      }else if(!v||!declaration.initialized){
        fe_semantic_error(first.loc,"declaration in the controlling expression must have an initializer");
        v=NULL;
      }
      if(v){
        *e=(Expr){.kind=X_VAR,.type=v->type,.loc=first.loc,.var=v};v->referenced=true;
      } else *e=(Expr){.kind=X_INT,.type=fe_integer(32,false,3),.loc=first.loc};
    }
  }else e=p_expr(p);
  p_expect(p,")");return e;
}
/* The selection header has the lifetime of its entire statement. An
   existing lexical block executes the declaration once, protects its VM
   region and unwinds cleanup on any exit; the IF/SWITCH CFG is unchanged. */
static Stmt *with_selection_declaration(Stmt *ini,Stmt *s){
  if(!ini)return s;
  Stmt **last=&ini->body;while(*last)last=&(*last)->next;
  *last=s;ini->lexical_scope=true;return ini;
}
static Expr *condition(Expr *e) {
  e=p_value(e);
  if (!fe_has_truth(e->type))
    fe_error(e->loc,"controlling expression must have scalar type");
  return e;
}
/* C99 made a selection/iteration itself and each of its substatements
   separate blocks. A compound body already creates the required scope. */
static bool control_blocks(Parser *p) {
  return !p->options || p->options->standard_year>=1999;
}
static Stmt *control_body(Parser *p) {
  size_t first=p->pos;
  bool braced=fe_eq(p_peek(p),"{");
  Stmt *b;
  if(!control_blocks(p)||braced)b=p_stmt(p);
  else {
    b=statement(S_BLOCK,p_peek(p).loc);
    b->lexical_scope=true;
    p_enter(p);b->body=p_stmt(p);p_leave(p);
  }
  if(!braced&&p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_CONTROL_BODY,first,p->pos,b);
  return b;
}
/* Only the immediately labeled control statement's body is in scope.
   Its initializer, condition and increment are not named jump targets. */
static Stmt *named_body(Parser *p,Stmt *target,Label *name) {
  Context *c=p->scope->ctx;
  NamedControl f={name,target,c->named};
  bool loop=target->kind!=S_SWITCH;
  if(name)c->named=&f;
  if(loop)++c->loop_depth;
  Stmt *body=control_body(p);
  if(loop)--c->loop_depth;
  c->named=f.outer;
  return body;
}
/* Switch dispatch uses promoted values. Diagnostics also need the original
   integer values and the domain of a narrower controlling expression. A
   sign-and-magnitude view handles those comparisons without converting a
   full-width unsigned constant to a host signed type. */
typedef struct { CaseWord magnitude; bool negative; } CaseNumber;
static CaseWord case_bits(Parser *p, Expr *e) {
  uint64_t lo,hi; p_const_words(p,e,&lo,&hi);
  return ((CaseWord)hi<<64)|lo;
}
static CaseNumber case_number(CaseWord bits,Type *t) {
  bool negative=!t->uns && (bits>>127)!=0;
  return (CaseNumber){negative?0-bits:bits,negative};
}
static bool case_same(CaseNumber a,CaseNumber b) {
  return a.magnitude==b.magnitude && a.negative==b.negative;
}
static CaseWord case_mask(unsigned n) {
  return ~(CaseWord)0>>(128-n);
}
static CaseWord case_order(CaseWord u,Type *t) {
  u &= case_mask(t->bits);
  return t->uns ? u : u ^ ((CaseWord)1<<(t->bits-1));
}
static int case_bound(CaseNumber n,unsigned bits,bool uns) {
  CaseWord sign=(CaseWord)1<<(bits-1);
  if(n.negative)return uns||n.magnitude>sign?-1:0;
  return n.magnitude>(uns?case_mask(bits):sign-1)?1:0;
}
static const char *case_decimal(CaseNumber n,char *buf) {
  char *end=buf+40;*end='\0';
  do {
    *--end=(char)('0'+n.magnitude%10);
    n.magnitude/=10;
  } while(n.magnitude);
  if(n.negative)*--end='-';
  return end;
}
static const char *case_type_name(Type *t,char *buf,size_t cap) {
  if(t->kind==TY_BOOL)return "_Bool";
  if(t->kind==TY_ENUM&&t->base)t=t->base;
  if(t->is_plain_char)return "char";
  if(!t->rank){snprintf(buf,cap,"%s_BitInt(%u)",t->uns?"unsigned ":"",t->bits);return buf;}
  switch(t->rank) {
  case 1:return t->uns?"unsigned char":"signed char";
  case 2:return t->uns?"short unsigned int":"short int";
  case 3:return t->uns?"unsigned int":"int";
  case 4:return t->uns?"long unsigned int":"long int";
  case 5:return t->uns?"long long unsigned int":"long long int";
  default:return t->uns?"unsigned __int128":"__int128";
  }
}
/* GNU case labels may fold an integer sentinel cast to a pointer and back.
   The address must be purely numeric: a relocation for an object/function,
   or a runtime pointer, is never a valid switch key. Keep the exception
   here rather than broadening C integer constant expressions everywhere. */
static bool case_constant(Parser *p,Expr *e) {
  if(p_is_ice(e))return true;
  if(e->kind!=X_CAST||!fe_is_integer(e->type)||e->a->kind!=X_CAST||
     e->a->type->kind!=TY_PTR||e->type->bits>e->a->type->bits||
     !p_is_ice(e->a->a))return false;
  const FeOptions *o=p->options;
  if(o&&!p->extension_expression) {
    const char *msg="case label is not an integer constant expression [-Wpedantic]";
    if(o->pedantic_errors || (o->warn_pedantic&&o->werror&&!o->quiet))
      fe_semantic_error(e->loc,"%s",msg);
    else if(o->warn_pedantic)fe_warn(e->loc,"%s",msg);
  }
  return true;
}
typedef struct { Expr *converted; CaseWord bits; CaseNumber from,to; } CaseEndpoint;
static CaseEndpoint case_endpoint(Parser *p,Expr *e,Type *ct) {
  Expr *converted=p_convert(e,ct);
  CaseWord source=case_bits(p,e),bits=case_bits(p,converted);
  return (CaseEndpoint){converted,bits,case_number(source,e->type),case_number(bits,ct)};
}
static void case_conversion(Parser *p,SrcLoc loc,Expr *e,Type *ct,CaseEndpoint v,bool range) {
  if (case_same(v.from,v.to)) return;
  const FeOptions *o=p->options;
  char from[41],to[41],typename[40],sourcename[40];
  if(range&&o&&!p->extension_expression&&(o->pedantic_errors||o->warn_pedantic)) {
    const char *fmt="conversion of '%s' to '%s' in range expression changes value to '%s' [-Wpedantic]";
    if(o->pedantic_errors)fe_semantic_error(loc,fmt,case_decimal(v.from,from),case_type_name(ct,typename,sizeof typename),case_decimal(v.to,to));
    else fe_warn(loc,fmt,case_decimal(v.from,from),case_type_name(ct,typename,sizeof typename),case_decimal(v.to,to));
  } else if ((!o||!o->no_warn_overflow) &&
            (case_bound(v.from,ct->bits,ct->uns&&e->type->uns)!=0) &&
            (ct->uns||!e->type->uns||case_bound(v.from,ct->bits,true)!=0||
             (o&&(o->warn_pedantic||o->pedantic_errors)))) {
    /* Negative values fitting the signed counterpart (e.g. case -1 for
       unsigned int) are not ordinary -Woverflow diagnostics. */
    fe_warn(loc,"%sconversion from '%s' to '%s' changes value from '%s' to '%s' [-Woverflow]",
            ct->uns?(e->type->uns?"":"unsigned "):"overflow in ",
            case_type_name(e->type,sourcename,sizeof sourcename),case_type_name(ct,typename,sizeof typename),
            case_decimal(v.from,from),case_decimal(v.to,to));
  }
}
static void case_extension(Parser *p,SrcLoc at) {
  const FeOptions *o=p->options;
  if(!o||p->extension_expression||o->warn_c23_c2y<0)return;
  const char *msg="ISO C does not support range expressions in switch statements before C2Y";
  if(o->pedantic_errors)fe_semantic_error(at,"%s [-Wpedantic]",msg);
  else if(o->warn_pedantic||o->warn_c23_c2y>0)
    fe_warn(at,"%s [%s]",msg,o->warn_pedantic?"-Wpedantic":"-Wc23-c2y-compat");
}
static void case_domain(Parser *p,Switch *sw,SrcLoc at,CaseNumber low,CaseNumber high) {
  if(!sw->domain_bits||(p->options&&p->options->no_warn_switch_range))return;
  int a=case_bound(low,sw->domain_bits,sw->domain_uns),b=case_bound(high,sw->domain_bits,sw->domain_uns);
  if(b<0)fe_warn(at,"case label value is less than minimum value for type [-Wswitch-outside-range]");
  else if(a>0)fe_warn(at,"case label value exceeds maximum value for type [-Wswitch-outside-range]");
  else {
    if(a<0)fe_warn(at,"lower value in case label range less than minimum value for type [-Wswitch-outside-range]");
    if(b>0)fe_warn(at,"upper value in case label range exceeds maximum value for type [-Wswitch-outside-range]");
  }
}
static Stmt *parse_stmt(Parser *p,Label *direct,bool follows_label);
/* The identifier after standard attributes can be a typedef in the ordinary
   namespace and still name a label. In contrast, 'enum :' is a type specifier. */
static bool typedef_label_start(Parser *p) {
  Tok t=p_peek(p);
  if(t.kind!=T_IDENT||p->pos+1>=p->len||!fe_eq(p->toks[p->pos+1],":"))return false;
  Var *v=p_lookup(p,t.text);
  return v&&v->kind==V_TYPEDEF;
}
/* These two positions are accepted as pre-C23 extensions. Diagnose
   them without disrupting label binding, switch edges or declaration scope. */
static void free_label_diagnostic(Parser *p,SrcLoc at,const char *message) {
  const FeOptions *o=p->options;
  if(!o||o->quiet||p->extension_expression)return;
  bool pedantic=!o->c23&&(o->warn_pedantic||o->pedantic_errors);
  bool implicit=o->warn_c11_c23>0||(o->warn_c11_c23==0&&pedantic);
  if(o->warn_free_labels<0||(!o->warn_free_labels&&!implicit))return;
  if(o->free_label_severity>0||
     (!o->free_label_severity&&(o->werror||(!o->c23&&o->pedantic_errors))))
    fe_semantic_error(at,"%s [-Wfree-labels]",message);
  else fe_group_warn(at,-1,"%s [-Wfree-labels]",message);
}
static void labeled_declaration_diagnostic(Parser *p) {
  Tok t=p_peek(p);
  /* The declaration itself applies the GNU suppression after this point. */
  if(!fe_eq(t,"__extension__"))
    free_label_diagnostic(p,t.loc,
      "a label can only be part of a statement and a declaration is not a statement");
}
static Stmt *after_label(Parser *p,Label *name,SrcLoc loc) {
  if(name&&(fe_eq(p_peek(p),"__attribute__")||fe_eq(p_peek(p),"__attribute"))){
    bool nonempty=false;
    FeAttrs *a=p_gnu_label_attrs(p,&nonempty);
    fe_attr_validate(p,a,ATTR_LABEL);
    fe_attr_merge(&name->attrs,a);
    if(nonempty&&(!p->options||!p->options->no_attributes)&&
       !fe_has_brackets(p)&&!fe_eq(p_peek(p),"__extension__")&&
       (is_assert(p)||(p_is_type(p)&&!typedef_label_start(p))))
      fe_warn(loc,"GNU-style attribute between label and declaration appertains to the label [-Wattributes]");
  }
  if(fe_eq(p_peek(p),"}")){
    free_label_diagnostic(p,loc,"label at end of compound statement");
    return statement(S_EMPTY,p_peek(p).loc);
  }
  return parse_stmt(p,name,true);
}
static bool bracket_attributes(Parser *p) {
  bool found=false;
  while (fe_eq(p_peek(p),"[") && p->pos+1<p->len && fe_eq(p->toks[p->pos+1],"[")) {
    Tok t=p_next(p); p_next(p); found=true; unsigned depth=0;
    for (;;) {
      Tok a=p_next(p);
      if (a.kind==T_EOF) fe_error(t.loc,"unterminated attribute specifier");
      if (fe_eq(a,"]") && !depth && p_accept(p,"]")) break;
      if (fe_eq(a,"(") || fe_eq(a,"[") || fe_eq(a,"{")) depth++;
      else if (fe_eq(a,")") || fe_eq(a,"]") || fe_eq(a,"}")) {
        if (!depth) fe_error(a.loc,"unmatched delimiter in attribute");
        depth--;
      }
    }
  }
  return found;
}
/* Stop the literal parser immediately after the final adjacent string, so
 * the parentheses containing an asm operand are not parsed as a call. */
static const char *asm_string(Parser *p) {
  Tok tok=p_peek(p); size_t start=p->pos,end=start,len=p->len;
  while (end<len && p->toks[end].kind==T_STRING) {
    if (p->toks[end].text[0]!='"') fe_error(p->toks[end].loc,"asm requires ordinary string literals");
    ++end;
  }
  if (end==start) fe_error(tok.loc,"asm requires a string literal");
  p->len=end; Expr *e=p_assignment(p); p->len=len;
  if (e->kind!=X_STRING || !e->len || e->len!=strlen(e->str_bytes)+1)
    fe_error(tok.loc,"invalid assembler string");
  return e->str_bytes;
}
static bool asm_colon(Parser *p,unsigned *pending) {
  if (*pending) { --*pending; return true; }
  if (p_accept(p,"::")) { *pending=1; return true; }
  return p_accept(p,":");
}
static bool asm_section_end(Parser *p,unsigned pending) {
  return pending || fe_eq(p_peek(p),":") || fe_eq(p_peek(p),"::") || fe_eq(p_peek(p),")");
}
static bool asm_lv(Expr *e) {
  return e->kind==X_VAR || e->kind==X_DEREF || e->kind==X_INDEX || e->kind==X_FIELD || e->kind==X_INIT_LIST;
}
static FeAsmArg *asm_args(Parser *p,Strs *names,bool output,SrcLoc statement_loc) {
  FeAsmArg *head=NULL,**tail=&head;
  do {
    Tok t=p_peek(p); FeAsmArg *arg=fe_ast_alloc(sizeof(*arg)); *tail=arg;tail=&arg->next;
    if (p_accept(p,"[")) {
      Tok name=ident(p);p_expect(p,"]");
      for (size_t i=0;i<names->len;i++) if (!strcmp(names->data[i],name.text)) fe_error(name.loc,"duplicate asm operand name '%s'",name.text);
      fe_strpush(names,name.text); arg->name=name.text;
    }
    arg->constraint=asm_string(p);
    const char *con=arg->constraint;
    bool output_spelling=con[0]=='='||con[0]=='+'||
      (con[0]=='&'&&(con[1]=='='||con[1]=='+'));
    if (!con[0] || output != output_spelling)
      fe_error(t.loc,"invalid %s asm constraint '%s'",output?"output":"input",arg->constraint);
    p_expect(p,"(");arg->expr=p_expr(p);p_expect(p,")");
    if(arg->expr->type->kind==TY_POSIT||fe_posit_signature(arg->expr->type))
      fe_error(t.loc,"posit inline assembly operands require an explicit bit representation");
    if(arg->expr->type->address_space)
      fe_error(t.loc,"inline assembly operands in x86 named address spaces are unsupported; use an explicit value temporary");
    if (p_nested_designator(arg->expr)) p_require_complete_value(arg->expr);
    if (output && (!asm_lv(arg->expr) || arg->expr->type->is_const))
      fe_error(t.loc,"asm output must be a modifiable lvalue");
    if(output)fe_asm_check_flag_output(statement_loc,arg->constraint,arg->expr->type);
    if(arg->expr->kind==X_VAR && arg->expr->var->kind==V_GLOBAL_RSP &&
       strcmp(arg->constraint,output?"+r":"r"))
      fe_error(t.loc,"reserved stack register accepts only r input or +r balanced asm constraint");
  } while (p_accept(p,","));
  return head;
}
static Stmt *asm_statement(Parser *p) {
  Tok start=p_next(p);Stmt *s=statement(S_ASM,start.loc);FeAsm *a=fe_ast_alloc(sizeof(*a));s->assembly=a;
  bool is_goto=false;
  while (true) {
    if (p_accept(p,"volatile") || p_accept(p,"__volatile__") || p_accept(p,"__volatile")) a->is_volatile=true;
    else if (p_accept(p,"inline") || p_accept(p,"__inline__") || p_accept(p,"__inline")) {}
    else if (p_accept(p,"goto")) is_goto=true;
    else break;
  }
  p_expect(p,"("); a->text=asm_string(p); unsigned pending=0; Strs names={0};
  for (unsigned n=0;asm_colon(p,&pending);++n) {
    if (n>3 || (n==3 && !is_goto)) fe_error(start.loc,"too many asm operand sections");
    a->extended=true; if (asm_section_end(p,pending)) continue;
    if (n==0) a->outputs=asm_args(p,&names,true,start.loc);
    else if (n==1) a->inputs=asm_args(p,&names,false,start.loc);
    else if (n==2) do {fe_strpush(&a->clobbers,asm_string(p));}while(p_accept(p,","));
    else do {
      Tok n=ident(p);fe_strpush(&a->label_spellings,n.text);
      fe_strpush(&a->labels,jump_label(p,n,start.loc));
    }while(p_accept(p,","));
  }
  if (is_goto && !a->labels.len) fe_error(start.loc,"asm goto requires labels");
  if (!a->outputs || is_goto) a->is_volatile=true;
  /* Select the actual target dialect before any cross-fragment symbol,
     CFG, or relocation analysis. Basic asm is not a GNU template. */
  if (a->extended) a->text=fe_asm_att_template(start.loc,a->text);
  p_expect(p,")");p_expect(p,";");return s;
}
enum { FALLTHROUGH_NONE,FALLTHROUGH_CASE,FALLTHROUGH_OTHER };
/* Empty statements and labels alone do not execute code. A case or default
   in a following compound statement can still be the next statement. */
static int fallthrough_entry(const Stmt *s){
  for(;s;s=s->next){
    if(s->kind==S_CASE||s->kind==S_DEFAULT)return FALLTHROUGH_CASE;
    if(s->kind==S_EMPTY&&!s->explicit_fallthrough)continue;
    if(s->kind==S_BLOCK||s->kind==S_LABEL){
      int body=fallthrough_entry(s->body);
      if(body!=FALLTHROUGH_NONE)return body;
      continue;
    }
    return FALLTHROUGH_OTHER;
  }
  return FALLTHROUGH_NONE;
}
static void check_fallthrough(Stmt *s,int after){
  for(;s;s=s->next){
    int next=fallthrough_entry(s->next);
    if(next==FALLTHROUGH_NONE)next=after;
    if(s->explicit_fallthrough&&next!=FALLTHROUGH_CASE)
      fe_semantic_error(s->loc,"attribute 'fallthrough' not preceding a case label or default label");
    switch(s->kind){
    case S_BLOCK: case S_CASE: case S_DEFAULT: case S_LABEL:
      check_fallthrough(s->body,next);break;
    case S_IF:
      check_fallthrough(s->body,next);check_fallthrough(s->other,next);break;
    case S_FOR: case S_WHILE: case S_DO:
      /* A loop can only fall through to a label in the same iteration. */
      check_fallthrough(s->body,FALLTHROUGH_NONE);break;
    default:break; /* Nested switches validate their own attributes. */
    }
  }
}
Stmt *p_stmt(Parser *p){
  size_t first=p->pos;
  Stmt *s=parse_stmt(p,NULL,false);
  if(p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_STMT,first,p->pos,s);
  return s;
}
/* musttail has statement semantics, not an ignorable declaration hint.
 * Recognize the standalone GNU spelling and its C23 vendor equivalent.
 * Other placements, attribute lists and arguments fail closed. */
static bool accept_musttail(Parser *p){
  size_t mark=p->pos;
  bool gnu=p_accept(p,"__attribute__")||p_accept(p,"__attribute");
  if(gnu){
    if(!p_accept(p,"(")||!p_accept(p,"("))goto miss;
  }else if(!p_accept(p,"[")||!p_accept(p,"[")||
           !(p_accept(p,"gnu")||p_accept(p,"__gnu__")||p_accept(p,"clang"))||!p_accept(p,"::"))goto miss;
  if(!p_accept(p,"musttail")&&!p_accept(p,"__musttail__"))goto miss;
  if(!p_accept(p,gnu?")":"]")||!p_accept(p,gnu?")":"]"))
    fe_error(p_peek(p).loc,"musttail does not take arguments or share an attribute list");
  return true;
miss:p->pos=mark;return false;
}
static bool musttail_word(Type *t){
  return t->kind==TY_PTR||(t->kind==TY_INT&&t->bits<=64);
}
static void check_musttail(Parser *p,Expr *e,SrcLoc at){
  if(e->kind!=X_CALL)fe_error(at,"musttail requires returning a call without conversion");
  Type *ft=e->a->type;if(ft->kind==TY_PTR)ft=ft->base;
  Type *here=fe_var_definition_type(p->function);
  if(ft->kind!=TY_FN||!ft->prototype||!here->prototype||ft->vararg||here->vararg||
     ft->ms_abi||here->ms_abi||!fe_types_compatible(here,ft,true))
    fe_error(at,"musttail requires matching nonvariadic SysV prototypes");
  if(here->base->kind!=TY_VOID&&!musttail_word(here->base))
    fe_error(at,"musttail requires a scalar integer, pointer or void result");
  unsigned n=0;
  for(Var *v=ft->params;v;v=v->next)
    if(++n>6||!musttail_word(v->type))
      fe_error(at,"musttail supports up to six integer or pointer arguments");
  if(fe_var_lexical_owner(p->function))fe_error(at,"musttail cannot transfer a nested frame");
  fe_var_rare_ensure(p->function)->has_musttail=true;
}
static Stmt *parse_stmt(Parser *p,Label *direct,bool follows_label) {
  Tok t=p_peek(p); Context *c=p->scope->ctx;
  size_t first=p->pos;
  /* Rewind only for declarations so the type parser can apply attributes
   * such as gnu::aligned instead of discarding them as statement hints. */
  bool mandatory=accept_musttail(p);
  if(mandatory){
    t=p_peek(p);
    if(!fe_eq(t,"return"))fe_error(t.loc,"musttail must precede return");
    if(!p->options||!p->options->native_musttail)
      fe_error(t.loc,"musttail requires the native x86-64 SysV C target without unwind instrumentation");
  }
  size_t attrs=p->pos;
  FeAttrs *label_attrs=NULL;
  if (bracket_attributes(p)) {
    if (p_is_type(p)&&!typedef_label_start(p)) {
      if(follows_label)labeled_declaration_diagnostic(p);
      p->pos=attrs; return declaration(p,false);
    }
    p->pos=attrs; label_attrs=p_statement_attrs(p);
    t=p_peek(p);
    bool label=p->pos+1<p->len && t.kind==T_IDENT && fe_eq(p->toks[p->pos+1],":");
    fe_attr_validate(p,label_attrs,(label||fe_eq(t,"case")||fe_eq(t,"default"))?
                     ATTR_LABEL:fe_eq(t,";")?ATTR_NULL_STATEMENT:ATTR_STATEMENT);
  }
  if (fe_eq(t,"__asm__") || fe_eq(t,"__asm") || (fe_bare_asm(p->options) && fe_eq(t,"asm"))) return asm_statement(p);
  if (fe_eq(t,"{")) return block(p,true);
  if(fe_eq(t,"__label__"))fe_error(t.loc,"local label declarations must precede all block declarations and statements");
  Stmt *s=statement(S_EMPTY,t.loc);
  if (p_accept(p,";")) {
    if(label_attrs&&label_attrs->diag&&label_attrs->diag->fallthrough_at.path){
      SrcLoc at=label_attrs->diag->fallthrough_at;
      if(!c->sw||c->stmt_expr!=c->sw->expr)fe_semantic_error(at,"invalid use of attribute 'fallthrough'");
      else {s->loc=at;s->explicit_fallthrough=true;c->sw->has_fallthrough=true;}
    }
    return s;
  }
  if (p_accept(p,"return")) {
    s->kind=S_RETURN;s->musttail=mandatory;
    if (p_accept(p,";")) {
      if(mandatory)fe_error(t.loc,"musttail requires returning a call");
      if (p->function->type->base->kind!=TY_VOID) fe_error(t.loc,"non-void function must return a value");
    } else {
      Expr *e=p_expr(p); Type *ret=p->function->type->base;
      if(mandatory)check_musttail(p,e,t.loc);
      if (ret->kind==TY_VOID && e->type->kind!=TY_VOID) fe_error(t.loc,"value returned from void function");
      s->expr=mandatory||ret->kind==TY_VOID?e:p_assign_value(p,e,ret); p_expect(p,";");
    }
    return s;
  }
  if (p_accept(p,"if")) {
    bool scoped=control_blocks(p); if(scoped)p_enter(p);
    Stmt *ini=NULL;
    s->kind=S_IF; s->expr=condition(selection_test(p,&scoped,&ini)); s->body=control_body(p);
    if (p_accept(p,"else")) s->other=control_body(p);
    if(scoped)p_leave(p);
    return with_selection_declaration(ini,s);
  }
  if (p_accept(p,"while")) {
    bool scoped=control_blocks(p); if(scoped)p_enter(p);
    s->kind=S_WHILE; s->expr=condition(paren_expr(p)); s->body=named_body(p,s,direct);
    if(scoped)p_leave(p);
    return s;
  }
  if (p_accept(p,"do")) {
    bool scoped=control_blocks(p); if(scoped)p_enter(p);
    s->kind=S_DO; s->body=named_body(p,s,direct);
    size_t tail=p->pos; p_expect(p,"while");
    if(p->options&&p->options->parse_observe)
      p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_DO_TAIL,tail,p->pos,s);
    s->expr=condition(paren_expr(p)); p_expect(p,";");
    if(scoped)p_leave(p);
    return s;
  }
  if (p_accept(p,"for")) {
    p_expect(p,"(");
    /* Preserve legacy GNU declaration initializers as an extension. */
    bool scoped=control_blocks(p)||p_is_type(p); if(scoped)p_enter(p);
    s->kind=S_FOR; s->lexical_scope=scoped;
    if (p_is_type(p)) {
      s->initial=declaration(p,false);
      check_for_init_declarations(p,t.loc);
    }
    else if (!p_accept(p,";")) {
      Stmt *init=statement(S_EXPR,p_peek(p).loc); init->expr=p_expr(p);
      p_require_complete_value(init->expr);
      s->initial=init; p_expect(p,";");
    }
    if (!p_accept(p,";")) { s->expr=condition(p_expr(p)); p_expect(p,";"); }
    if (!p_accept(p,")")) { s->step=p_expr(p); p_require_complete_value(s->step); p_expect(p,")"); }
    s->body=named_body(p,s,direct); if(scoped)p_leave(p);
    return s;
  }
  if (p_accept(p,"switch")) {
    bool scoped=control_blocks(p); if(scoped)p_enter(p);
    Stmt *ini=NULL;
    s->kind=S_SWITCH; s->expr=selection_test(p,&scoped,&ini);
    Type *input=s->expr->type;
    if(!fe_is_integer(input)||input->incomplete||!input->bits){
      fe_semantic_error(s->expr->loc,"switch quantity not an integer of complete type");
      input=fe_integer(32,false,3);
    }
    Type *ct=input->kind==TY_ENUM&&input->base?input->base:input;
    unsigned domain=input->bits;
    if(s->expr->kind==X_FIELD&&s->expr->field->bit_width)domain=s->expr->field->bit_width;
    if(ct->kind==TY_BOOL||(ct->rank&&ct->rank<=3&&domain<32))ct=fe_integer(32,false,3);
    s->expr=p_convert(s->expr,ct);
    Switch sw={.control=ct,.domain_bits=domain<ct->bits?domain:0,
               .domain_uns=input->uns,.outer=c->sw,.origin=p->scope->vm,.expr=c->stmt_expr};
    c->sw=&sw;
    s->body=named_body(p,s,direct); c->sw=sw.outer;
    if(sw.has_fallthrough)check_fallthrough(s->body,FALLTHROUGH_NONE);
    if(scoped)p_leave(p);
    return with_selection_declaration(ini,s);
  }
  if (p_accept(p,"case")) {
    if (!c->sw) fe_error(t.loc,"case outside switch");
    if (!can_jump(c->sw->origin,p->scope->vm)) fe_error(t.loc,"case enters variably modified scope or cleanup declaration");
    s->kind=S_CASE; Type *ct=c->sw->control; Expr *e=p_assignment(p);
    bool range=p_accept(p,"...");
    Expr *end=range?p_assignment(p):e;
    if(range)case_extension(p,t.loc);
    bool low_valid=case_constant(p,e), high_valid=!range||case_constant(p,end);
    if(!low_valid||!high_valid) {
      fe_semantic_error(t.loc,range?"case range endpoint is not an integer constant":"case label does not reduce to an integer constant");
      s->case_empty=true; /* recover the labeled statement, not an invented case key */
    } else {
      CaseEndpoint low=case_endpoint(p,e,ct),high=range?case_endpoint(p,end,ct):low;
      s->expr=low.converted;
      s->step=range?high.converted:NULL;
      case_conversion(p,t.loc,e,ct,low,range);
      if(range&&(!case_same(low.from,high.from)||!fe_builtin_types_compatible(e->type,end->type)))
        case_conversion(p,t.loc,end,ct,high,true);
      CaseWord lo=case_order(low.bits,ct),hi=case_order(high.bits,ct);
      if(hi<lo) {
        fe_warn(t.loc,"empty range specified");
        s->case_empty=true;
      } else {
        Switch *sw=c->sw;
        unsigned at=0,count=sw->ncases;
        while(at<count){unsigned mid=at+(count-at)/2;if(sw->cases[mid].low<lo)at=mid+1;else count=mid;}
        bool overlap=(at>0&&sw->cases[at-1].high>=lo)||
                     (at<sw->ncases&&sw->cases[at].low<=hi);
        if(overlap)fe_semantic_error(t.loc,lo==hi?"duplicate case value":"duplicate (or overlapping) case value");
        else {
          if(sw->ncases==sw->casecap){
            unsigned cap=sw->casecap?sw->casecap*2:16;
            Case *grown=parse_alloc(c,cap*sizeof(*grown));
            if(sw->ncases)memcpy(grown,sw->cases,sw->ncases*sizeof(*grown));
            sw->cases=grown;sw->casecap=cap;
          }
          memmove(&sw->cases[at+1],&sw->cases[at],(sw->ncases-at)*sizeof(*sw->cases));
          sw->cases[at]=(Case){lo,hi};sw->ncases++;
          case_domain(p,sw,t.loc,low.to,high.to);
        }
      }
    }
    p_expect(p,":");
    if(p->options&&p->options->parse_observe)
      p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_CASE,first,p->pos,s);
    s->body=after_label(p,NULL,t.loc); return s;
  }
  if (p_accept(p,"default")) {
    if (!c->sw || c->sw->has_default) fe_error(t.loc,"unexpected default label");
    if (!can_jump(c->sw->origin,p->scope->vm)) fe_error(t.loc,"default enters variably modified scope or cleanup declaration");
    c->sw->has_default=true; s->kind=S_DEFAULT; p_expect(p,":");
    if(p->options&&p->options->parse_observe)
      p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_CASE,first,p->pos,s);
    s->body=after_label(p,NULL,t.loc); return s;
  }
  if (p_accept(p,"goto")) {
    if (p_accept(p,"*")) {
      if (!p->options) fe_error(t.loc,"indirect goto requires GNU mode");
      p_pedantic(p,t.loc,"ISO C forbids 'goto *expr;'");
      s->kind=S_GOTO; s->expr=p_value(p_expr(p));
      if (s->expr->type->kind!=TY_PTR) fe_error(t.loc,"computed goto requires a pointer");
      Jump *j=parse_alloc(c,sizeof(*j));
      *j=(Jump){.origin=p->scope->vm,.expr=c->stmt_expr,.loc=t.loc,.next=c->indirect};c->indirect=j;
      p_expect(p,";"); return s;
    }
    Tok n=ident(p);
    s->kind=S_GOTO;s->label=jump_label(p,n,t.loc);p_expect(p,";");return s;
  }
  if (p_accept(p,"break") || p_accept(p,"continue")) {
    s->kind=fe_eq(t,"break")?S_BREAK:S_CONTINUE;
    if(p_peek(p).kind==T_IDENT){
      Tok n=p_next(p);
      if(!p->options||!p->options->c2y)
        fe_semantic_error(n.loc,"ISO C does not support '%s' statement with an identifier operand before C2Y",t.text);
      else {
        Label *l=find_label(p,n);NamedControl *f=c->named;
        while(f&&f->label!=l)f=f->outer;
        if(!f)
          fe_semantic_error(n.loc,s->kind==S_BREAK?
            "'break' label does not name an enclosing loop or 'switch'":
            "'continue' label does not name an enclosing loop");
        else if(s->kind==S_CONTINUE&&f->target->kind==S_SWITCH)
          fe_semantic_error(n.loc,"label of 'continue' refers to a switch statement");
        else {
          l->named_used=true;
          f->target->has_named_control=true;
          s->named_target=f->target;
        }
      }
    }else if(!c->loop_depth&&(s->kind==S_CONTINUE||!c->sw))
      fe_error(t.loc,"'%s' outside its enclosing construct",t.text);
    p_expect(p,";"); return s;
  }
  /* "enum : T { ... }" starts an anonymous fixed-underlying declaration,
     not a label. A typedef name can still be a label in its own namespace. */
  if (t.kind==T_IDENT && p->pos+1<p->len && fe_eq(p->toks[p->pos+1],":") && !fe_eq(t,"enum")) {
    p_next(p); p_next(p); Label *l=label(p,t);
    if (l->defined) fe_error(t.loc,"duplicate label '%s'",t.text);
    l->defined=true;l->target=p->scope->vm;l->expr=c->stmt_expr;l->definition=s;
    fe_attr_merge(&l->attrs,label_attrs); s->kind=S_LABEL; s->label=l->key;
    if(p->options&&p->options->parse_observe)
      p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_LABEL,first,p->pos,s);
    s->body=after_label(p,l,t.loc); return s;
  }
  if (is_assert(p) || p_is_type(p)) {
    if(follows_label)labeled_declaration_diagnostic(p);
    return declaration(p,false);
  }
  s->kind=S_EXPR; s->expr=p_expr(p); p_require_complete_value(s->expr);
  p_expect(p,";"); return s;
}
static const char *linked_name(const Var *v) {
  const char *an=fe_var_asm_name(v);
  return an?an:v->name;
}
static bool has_alias(const Var *v) {
  const FeAttrs *va=fe_var_attrs(v);
  return va && va->alias;
}
static bool is_alias_target(const Var *v) {
  return (v->kind==V_OBJECT||v->kind==V_FUNCTION)&&(v->defined||has_alias(v));
}
static void link_aliases(Parser *p) {
  /* The argument names an ELF symbol, not necessarily a C identifier.
     Probe the common C spelling first and scan for explicit asm labels
     only when necessary. Every target must be defined in this unit. */
  for(Var *v=p->globals;v;v=v->next)if(has_alias(v)){
    const FeAttrs *va=fe_var_attrs(v);
    const char *name=va->alias;Binding *b=find(&p->scope->ctx->linkage,name);
    Var *target=b&&is_alias_target(b->var)&&!strcmp(linked_name(b->var),name)?b->var:NULL;
    if(!target)for(Var *x=p->globals;x;x=x->next)
      if(is_alias_target(x)&&!strcmp(linked_name(x),name)){target=x;break;}
    if(!target)fe_error(va->loc,"alias '%s' names undefined symbol '%s'",v->name,name);
    if(fe_posit_signature(target->type))
      fe_error(va->loc,"posit function cannot be exposed through an ELF alias");
    if(!strcmp(linked_name(v),name))
      fe_error(va->loc,"alias '%s' names its own assembler symbol",v->name);
    if(v->kind!=target->kind || v->tls!=target->tls)
      fe_error(va->loc,"alias '%s' has a different symbol kind from '%s'",v->name,name);
    fe_var_rare_ensure(v)->link_alias=target;
  }
  for(Var *v=p->globals;v;v=v->next)if(fe_var_link_alias(v)){
    const FeAttrs *va=fe_var_attrs(v);
    Var *slow=v,*fast=v;
    while(fe_var_link_alias(fast)&&fe_var_link_alias(fe_var_link_alias(fast))){
      slow=fe_var_link_alias(slow);fast=fe_var_link_alias(fe_var_link_alias(fast));
      if(slow==fast)fe_error(va->loc,"cyclic alias starting at '%s'",v->name);
    }
    Var *target=v;
    while(fe_var_link_alias(target))target=fe_var_link_alias(target);
    /* Flatten chains, even across weak intermediate names: overriding an
       intermediate alias at link time must not change this alias's value. */
    for(Var *x=v;x!=target;){
      Var *next=fe_var_link_alias(x);fe_var_rare_ensure(x)->link_alias=target;x=next;
    }
    const FeAttrs *ta=fe_var_attrs(target);
    if(va->section&&(!ta||!ta->section||
                          strcmp(va->section,ta->section)))
      fe_error(va->loc,"alias '%s' must use the same section as its target",v->name);
    if(v->kind==V_FUNCTION&&(v->type->ms_abi||target->type->ms_abi||v->type->preserve_none||target->type->preserve_none)&&
       (!v->type->prototype||!target->type->prototype||
        !fe_types_compatible(v->type,target->type,true)))
      fe_error(va->loc,"ms_abi alias '%s' requires the same calling convention and prototype as its target",v->name);
    if(v->kind==V_OBJECT){
      if(fe_var_link_alignment(v)>fe_var_link_alignment(target))
        fe_error(va->loc,"alias '%s' requires greater alignment than its target",v->name);
      if(v->type->incomplete&&fe_types_compatible(v->type,target->type,true))v->type=target->type;
      if(v->type->incomplete)fe_error(va->loc,"alias '%s' has incomplete type",v->name);
    }
    /* An alias definition emits no extra storage or body, but a retained
       alias must retain the defining section of the actual symbol. */
    if(va->retain){
      FeAttrs retain={.loc=va->loc,.retain=true};fe_attr_merge(&fe_var_rare_ensure(target)->attrs,&retain);
    }
    if(va->used||!v->internal)target->referenced=true;
    v->defined=true;
  }
}
Var *fe_parse(const Tokens *tokens,const FeOptions *options) {
  Parser p={.pragma_xfeatures=options?options->x64_subfeatures:0,.toks=tokens->data,.len=tokens->len,.options=options}; p_enter(&p);
  p.eof=(Tok){.kind=T_EOF,.text="",.loc=p.len?p.toks[p.len-1].loc:(SrcLoc){0}};
  p_init_type_words(&p);
  /* Match the GNU x86-64 builtin typedefs, not keywords or predefines:
     a matching typedef in a system header can redeclare either name. */
  if(!options||(options->target!=FE_TARGET_WASM32&&!options->assembler_i386)){
    type_alias(&p,"__int128_t",fe_integer(128,false,6),(SrcLoc){0});
    type_alias(&p,"__uint128_t",fe_integer(128,true,6),(SrcLoc){0});
  }
  while (p_peek(&p).kind!=T_EOF) {
    if(p_peek(&p).kind==T_X64_TARGET_PRAGMA){p.pragma_xfeatures=fe_token_hash(&p.toks[p.pos++]);continue;}
    if (p_accept(&p,";")) continue;
    size_t before=p.pos;
    if (bracket_attributes(&p)) {
      if (fe_eq(p_peek(&p),";")) {
        p.pos=before;fe_attr_validate(&p,p_statement_attrs(&p),ATTR_FILE_ATTR_DECL);
        p_expect(&p,";");continue;
      }
      if (is_assert(&p)) fe_error(p_peek(&p).loc,"attributes cannot precede a static assertion");
      p.pos=before;
    }
    Tok start=p_peek(&p);
    if (fe_eq(start,"__asm__") || fe_eq(start,"__asm") ||
        (fe_bare_asm(options) && fe_eq(start,"asm"))) {
      p_next(&p); p_expect(&p,"(");
      Tok tok=p_peek(&p);
      if (tok.kind!=T_STRING || tok.text[0]!='"') fe_error(tok.loc,"file-scope asm requires ordinary string literal");
      Expr *e=p_assignment(&p);
      if (e->kind!=X_STRING || !e->len || e->len!=strlen(e->str_bytes)+1)
        fe_error(tok.loc,"invalid file-scope assembler string");
      p_expect(&p,")"); p_expect(&p,";");
      Var *v=variable(V_MODULE_ASM,NULL,NULL,start.loc); v->initializer=e; append_global(&p,v);
      continue;
    }
    declaration(&p,true);
  }
  if(p.nodiscard_calls)
    for (Var *v=p.globals;v;v=v->next) fe_attr_value(&p,fe_var_initializer(v));
  for (Var *v=p.globals;v;v=v->next) {
    if(fe_posit_signature(v->type)&&v->referenced&&!fe_var_body(v))
      fe_error(v->loc,"referenced posit function must be defined in this translation unit");
    if(v->kind==V_FUNCTION&&v->body&&!v->internal&&v->inline_definition){
      v->inline_only=v->inline_def_gnu?v->inline_def_extern:!v->inline_file_external;
      const FeAttrs *va=fe_var_attrs(v);
      if(v->inline_only&&va&&(va->ctor_priority||va->dtor_priority))
        fe_error(v->loc,"constructor or destructor definition must emit an out-of-line body");
      if(v->inline_only){v->defined=false;v->external=true;}
    }
    if (v->kind!=V_OBJECT || !v->defined || !v->type->incomplete || has_alias(v)) continue;
    /* Its required completeness was checked at the point of definition;
       do not silently complete a C23 TLS array as a tentative definition. */
    if(v->tls&&options&&options->c23)continue;
    if (v->type->kind!=TY_ARRAY || v->type->base->incomplete) fe_error(v->loc,"incomplete definition of '%s'",v->name);
    Type *t=fe_ast_alloc(sizeof(*t)); *t=*v->type; t->count=1; t->size=t->base->size; t->incomplete=false; v->type=t;
  }
  check_inline_storage(&p);
  link_aliases(&p);
  if(options&&options->hosted&&options->x64_default_ms_abi){
    for(const Var *v=p.globals;v;v=v->next)
      if(v->kind==V_FUNCTION&&!v->internal&&(v->defined||fe_var_link_alias(v))&&
         v->type->ms_abi&&!strcmp(linked_name(v),"main"))
        fe_error(v->loc,"hosted ELF main requires sysv_abi with -mabi=ms");
  }
  p_leave(&p);
  return p.globals;
}
