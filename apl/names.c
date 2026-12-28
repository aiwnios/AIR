/* Flat workspace introspection. Nothing in a name is ever evaluated.
 * A deferred local need not be materialized to classify it as a variable. */
#include "apl.h"
#include <stdlib.h>
#include <string.h>

static bool ascii_start(unsigned c) {
  return (c>='A' && c<='Z') || (c>='a' && c<='z') || c=='_';
}
static bool ordinary_name(const char *s) {
  if (!ascii_start((unsigned char)*s++)) return false;
  for (; *s; ++s) if (!ascii_start((unsigned char)*s) && (*s<'0' || *s>'9')) return false;
  return true;
}

/* Return ten times the class. Follow a bare alias as AIRPL application does,
 * but cap the walk for an invalid cyclic or unresolved definition. */
static int binding_class(const AplCtx *ctx, const AplBinding *b) {
  if (!b) return 0;
  if (!b->is_func) return 21;
  for (unsigned i=0;i<32 && b && b->is_func;++i) {
    if (!b->fn_ast.nodes || b->fn_root>=b->fn_ast.len) return 33;
    const AplNode *n=&b->fn_ast.nodes[b->fn_root];
    if(n->kind==APL_N_DFN) return 32;
    if(n->kind!=APL_N_VAR) return 33;
    b=apl_lookup_var(ctx,n->name,n->name_hash);
  }
  return 33;
}
static const AplDfnLocal *find_local(const AplCtx *ctx, const char *name) {
  if (!ctx->dfn_depth) return NULL;
  const AplDfnFrame *fr=&ctx->dfn_stack[ctx->dfn_depth-1];
  for(unsigned i=0;i<fr->nlocals;++i) if(!strcmp(fr->locals[i].name,name)) return &fr->locals[i];
  return NULL;
}
static AplStatus class_row(AplCtx *ctx, const AplArray *a, uint64_t row,
                           uint64_t width, int *out) {
  uint64_t off=row*width, start=0, end=width;
  while(end && AT_CHAR(a,APL_OFF(a,off+end-1))==' ') --end;
  while(start<end && AT_CHAR(a,APL_OFF(a,off+start))==' ') ++start;
  bool root=end-start>=2 && AT_CHAR(a,APL_OFF(a,off+start))=='#' &&
            AT_CHAR(a,APL_OFF(a,off+start+1))=='.';
  if(root) start+=2;
  size_t len=(size_t)(end-start);
  char small[128], *name=small;
  if(len>=sizeof small && !(name=malloc(len+1)))
    return apl_set_err(ctx,APL_ERR_OOM,"WS FULL: name lookup");
  AplStatus status=APL_OK;
  for(size_t j=0;j<len;++j) {
    uint32_t c=AT_CHAR(a,APL_OFF(a,off+start+j));
    if(c>127 || c=='.' || c=='#') {
      status=apl_set_err(ctx,APL_ERR_UNSUPPORTED,
                         "UNSUPPORTED: system, Unicode or namespace name in ⎕NC"); goto done;
    }
    if(!c) { *out=-10; goto done; }
    name[j]=(char)c;
  }
  name[len]=0;
  *out=!ordinary_name(name)?-10:!root&&find_local(ctx,name)?21:
       binding_class(ctx,apl_lookup_var(ctx,name,apl_hash_name(name)));
done:
  if(name!=small) free(name);
  return status;
}
AplStatus apl_name_class(AplCtx *ctx, const AplArray *y, AplArray *out) {
  bool detailed=y->elem==APL_BOX;
  CHECK(detailed || y->elem==APL_CHAR,APL_ERR_DOMAIN,"DOMAIN ERROR: ⎕NC needs character names");
  CHECK(y->rank<=(detailed?1:2),APL_ERR_RANK,"RANK ERROR: ⎕NC names");
  uint64_t n=detailed?y->count:y->rank==2?y->extent[0]:1;
  TRY(apl_alloc(ctx,detailed?APL_F64:APL_I64,1,&n,out));
  for(uint64_t j=0;j<n;++j) {
    const AplArray *a=detailed?&AT_BOX(y,APL_OFF(y,j)):y;
    if(a->elem!=APL_CHAR || (detailed && a->rank>1)) {
      apl_release(out); return apl_set_err(ctx,APL_ERR_DOMAIN,"DOMAIN ERROR: expected a character name");
    }
    uint64_t width=a->rank==2?a->extent[1]:a->count;
    int c=0;
    AplStatus st=class_row(ctx,a,detailed?0:j,width,&c);
    if(st!=APL_OK) { apl_release(out); return st; }
    if(detailed) PTR_F64(out)[j]=c/10.0; else PTR_I64(out)[j]=c/10;
  }
  return APL_OK;
}
static int cmp_names(const void *x,const void *y) {
  return strcmp(*(const char *const *)x,*(const char *const *)y);
}
static bool initial_ok(const AplArray *x, const char *name) {
  if(!x) return true;
  for(uint64_t i=0;i<x->count;++i) if(AT_CHAR(x,APL_OFF(x,i))==(unsigned char)name[0]) return true;
  return false;
}
AplStatus apl_name_list(AplCtx *ctx, const AplArray *x, const AplArray *y, AplArray *out) {
  CHECK(y->rank<=1 && (!x || x->rank<=1),APL_ERR_RANK,"RANK ERROR: ⎕NL arguments");
  CHECK(!x || x->elem==APL_CHAR,APL_ERR_DOMAIN,"DOMAIN ERROR: ⎕NL left argument must be characters");
  CHECK((IS_INT(y->elem)||y->elem==APL_F64) && y->count,APL_ERR_DOMAIN,
        "DOMAIN ERROR: ⎕NL needs at least one numeric name class");
  bool vars=false,dfns=false,derived=false,boxed=false;
  for(uint64_t i=0;i<y->count;++i) {
    double c=apl_read_f64_at(y,APL_OFF(y,i)); if(c<0) { boxed=true; c=-c; }
    if(c==2.0 || c==2.1) vars=true;
    else if(c==3.0) dfns=derived=true;
    else if(c==3.2) dfns=true;
    else if(c==3.3) derived=true;
    else return apl_set_err(ctx,APL_ERR_UNSUPPORTED,"UNSUPPORTED: ⎕NL classes 2, 2.1, 3, 3.2 and 3.3 only");
  }
  const AplDfnFrame *fr=ctx->dfn_depth?&ctx->dfn_stack[ctx->dfn_depth-1]:NULL;
  uint64_t slots=(uint64_t)ctx->var_len+(fr?fr->nlocals:0);
  CHECK(slots<=SIZE_MAX/sizeof(char*),APL_ERR_LIMIT,"LIMIT ERROR: too many workspace names");
  const char **names=slots?malloc((size_t)slots*sizeof *names):NULL;
  CHECK(!slots || names,APL_ERR_OOM,"WS FULL: name list");
  size_t n=0,cols=0;
  for(uint32_t i=0;i<ctx->var_cap;++i) {
    const AplBinding *b=&ctx->vars[i];
    if(!b->name || !ordinary_name(b->name) || !initial_ok(x,b->name) || find_local(ctx,b->name)) continue;
    int c=binding_class(ctx,b);
    if((c==21 && vars) || (c==32 && dfns) || (c==33 && derived)) names[n++]=b->name;
  }
  if(vars && fr) for(unsigned i=0;i<fr->nlocals;++i) {
    const char *s=fr->locals[i].name;
    if(ordinary_name(s) && initial_ok(x,s)) names[n++]=s;
  }
  if(n>1) qsort(names,n,sizeof *names,cmp_names);
  for(size_t i=0;i<n;++i) {size_t width=strlen(names[i]); if(width>cols) cols=width;}
  uint64_t dim[2]={n,cols};
  AplStatus st=apl_alloc(ctx,boxed?APL_BOX:APL_CHAR,boxed?1:2,dim,out);
  if(st==APL_OK) for(size_t i=0;i<n;++i) {
    uint64_t width=strlen(names[i]); uint32_t *p;
    if(boxed) {
      AplArray *cell=&PTR_BOX(out)[i];
      st=apl_alloc(ctx,APL_CHAR,1,&width,cell);
      if(st!=APL_OK) { apl_release(out); break; }
      p=PTR_CHAR(cell);
    } else p=PTR_CHAR(out)+i*cols;
    for(size_t j=0;j<width;++j) p[j]=(unsigned char)names[i][j];
    if(!boxed) for(size_t j=width;j<cols;++j) p[j]=' ';
  }
  free(names);
  return st;
}
