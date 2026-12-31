/* C23 declaration attributes and diagnostic policy. Attribute metadata is
 * not part of C type compatibility or of run-time lowering. WG14 N3220
 * 6.7.13.3-.5 specifies applicability, redeclarations and the warnings. */
#include "fe.h"
#include <string.h>

bool fe_attr_option(FeOptions *o,const char *s) {
  if(!strcmp(s,"-Werror=deprecated-declarations")){
    o->deprecated_decl_severity=1;
    o->attr_warn_on|=FE_DEPRECATED;o->attr_warn_off&=~FE_DEPRECATED;return true;
  }
  if(!strcmp(s,"-Wno-error=deprecated-declarations")){
    o->deprecated_decl_severity=-1;return true;
  }
  if(!strcmp(s,"-Wunused")){o->unused_group=1;return true;}
  if(!strcmp(s,"-Wno-unused")){o->unused_group=-1;return true;}
  if(!strcmp(s,"-Wunused-const-variable")||!strcmp(s,"-Wunused-const-variable=2")){
    o->unused_const=2;return true;
  }
  if(!strcmp(s,"-Wunused-const-variable=1")){o->unused_const=1;return true;}
  if(!strcmp(s,"-Wno-unused-const-variable")||!strcmp(s,"-Wunused-const-variable=0")){
    o->unused_const=-1;return true;
  }
  if(!strcmp(s,"-Wattributes")){o->no_attributes=false;return true;}
  if(!strcmp(s,"-Wno-attributes")){o->no_attributes=true;return true;}
  if(!strcmp(s,"-Wall")) {o->attr_warn_group|=FE_UNUSED_VARIABLE|FE_UNUSED_LABEL;return true;}
  if(!strcmp(s,"-Wextra")) {o->attr_warn_group|=FE_UNUSED_PARAMETER;return true;}
  if(strncmp(s,"-W",2))return false;
  s+=2;bool off=!strncmp(s,"no-",3);
  if(off)s+=3;
  unsigned bit=!strcmp(s,"deprecated-declarations")?FE_DEPRECATED:
      !strcmp(s,"unused-result")?FE_UNUSED_RESULT:
      !strcmp(s,"unused-variable")?FE_UNUSED_VARIABLE:
      !strcmp(s,"unused-parameter")?FE_UNUSED_PARAMETER:
      !strcmp(s,"unused-label")?FE_UNUSED_LABEL:0;
  if(!bit)return false;
  if(off){o->attr_warn_off|=bit;o->attr_warn_on&=~bit;}
  else{o->attr_warn_on|=bit;o->attr_warn_off&=~bit;}
  return true;
}
bool fe_attr_enabled(const FeOptions *o,unsigned category) {
  unsigned active=FE_DEPRECATED|FE_UNUSED_RESULT;
  if(o){
    const unsigned unused=FE_UNUSED_VARIABLE|FE_UNUSED_LABEL;
    unsigned groups=o->attr_warn_group;
    if(o->unused_group>0)groups|=unused;
    if(o->unused_group<0)groups&=~unused;
    active=(active|groups|o->attr_warn_on)&~o->attr_warn_off;
  }
  return (active&category)!=0;
}
int fe_unused_const_level(const FeOptions *o) {
  if(o&&o->unused_const)return o->unused_const>0?o->unused_const:0;
  return fe_attr_enabled(o,FE_UNUSED_VARIABLE)?1:0;
}
bool fe_has_brackets(Parser *p) {
  return fe_eq(p_peek(p),"[") && p->pos+1<p->len && fe_eq(p->toks[p->pos+1],"[");
}
static unsigned skip_attr_args(Parser *p,bool count) {
  /* Called after accepting the opening parenthesis. Braces and brackets
     in ignored vendor arguments still participate in the grammar. */
  unsigned depth=1,args=count&&!fe_eq(p_peek(p),")");char closes[256]={')'};
  for(;;){
    Tok t=p_next(p);
    if(t.kind==T_EOF)fe_error(t.loc,"unterminated attribute arguments");
    char open=fe_eq(t,"(")?')':fe_eq(t,"[")?']':fe_eq(t,"{")?'}':0;
    char close=fe_eq(t,")")?')':fe_eq(t,"]")?']':fe_eq(t,"}")?'}':0;
    if(open){
      if(depth==sizeof closes)fe_error(t.loc,"attribute nesting exceeds implementation limit");
      closes[depth++]=open;
    }else if(close){
      if(close!=closes[depth-1])fe_error(t.loc,"unbalanced delimiter in attribute argument");
      if(!--depth)return args;
    }else if(count&&depth==1&&fe_eq(t,","))++args;
  }
}
void p_skip_attr_args(Parser *p) { (void)skip_attr_args(p,false); }
void fe_attr_type_alias(Parser *p,Tok name) {
  /* No target is resolved in a type position. Count arguments in the
     balanced token group, without interpreting a discarded target as a
     declaration attribute or evaluating it as a C expression. */
  unsigned argc=p_accept(p,"(")?skip_attr_args(p,true):0;
  if(argc!=1)fe_semantic_error(name.loc,"wrong number of arguments specified for 'alias' attribute");
  else if(!p->options||!p->options->no_attributes){
    const char *msg="'alias' attribute does not apply to types [-Wattributes]";
    if(p->options&&p->options->werror&&!p->options->quiet)fe_semantic_error(name.loc,"%s",msg);
    else fe_warn(name.loc,"%s",msg);
  }
}
static const char *reason(Parser *p,Tok name,bool legacy) {
  Tok open=p_peek(p);
  if(!p_accept(p,"("))return "";
  if(p_accept(p,")")){
    if(legacy)return "";
    fe_semantic_error(open.loc,"parentheses must be omitted if attribute argument list is empty");
    return NULL;
  }
  size_t first=p->pos,size=1;
  for(Tok t=p_peek(p);t.kind==T_STRING;t=p_peek(p)){
    size+=strlen(t.text)+1;
    p_next(p);
  }
  if(first==p->pos||!fe_eq(p_peek(p),")")){
    fe_semantic_error(p_peek(p).loc,first==p->pos?"expected a string literal for '%s' attribute":
                      "expected ')' after the string literal for '%s' attribute",name.text);
    p_skip_attr_args(p);return NULL;
  }
  /* Keep the token spelling for one-line diagnostic display, including
     escapes and adjacent quoted fragments. Parse the literal as well to
     reject malformed escapes rather than merely skipping a balanced group. */
  size_t end=p->pos,n=p->len;
  p->pos=first;p->len=end; (void)p_assignment(p); p->len=n;
  p_expect(p,")");
  char *out=fe_ast_alloc(size),*w=out;
  for(size_t i=first;i<end;++i){
    if(i>first)*w++=' ';
    size_t m=strlen(p->toks[i].text);memcpy(w,p->toks[i].text,m);w+=m;
  }
  *w=0; return out;
}
static FeAttrs *attrs_at(FeAttrs **p,SrcLoc loc) {
  if(!*p){*p=fe_ast_alloc(sizeof **p);(*p)->loc=loc;}
  return *p;
}
/* A function target changes legality inside its definition; unlike a pragma it
 * neither publishes feature macros nor grants permissions to its caller. We
 * only interpret the legacy XMM feature slice here. Never partially grant
 * a mixed list containing an unknown requirement. */
void fe_attr_x64_target(Parser *p,FeAttrs **attrs,Tok w) {
  if(!p_accept(p,"("))return;
  if(!p->options || p->options->target!=FE_TARGET_X86_64 || p_peek(p).kind!=T_STRING){
    p_skip_attr_args(p);return;
  }
  unsigned on=0,off=0,von=0,voff=0;bool unknown=false;
  do{
    Tok t=p_peek(p);
    if(t.kind!=T_STRING||t.text[0]!='"')fe_error(t.loc,"target requires ordinary string literals");
    Expr *e=p_assignment(p);
    if(e->kind!=X_STRING||e->len<2||strlen(e->str_bytes)+1!=e->len)
      fe_error(t.loc,"invalid target option string");
    const char *s=e->str_bytes;
    for(;;){
      const char *end=strchr(s,',');
      size_t n=end?(size_t)(end-s):strlen(s);
      bool disable=n>3&&!strncmp(s,"no-",3);
      if(disable){s+=3;n-=3;}
      int xi=fe_xf_index(s,n);
      unsigned bit=n==3&&!memcmp(s,"fma",3)?FE_X64_FMA:n==5&&!memcmp(s,"crc32",5)?FE_X64_CRC32:n==3&&!memcmp(s,"aes",3)?FE_X64_AES:
        n==6&&!memcmp(s,"pclmul",6)?FE_X64_PCLMUL:0;
      if(bit){
        if(disable){off|=bit;on&=~bit;}else{on|=bit;off&=~bit;}
      }
      if(xi>=0){
        uint32_t mask=disable?~xf_set(UINT32_MAX,(unsigned)xi,false):xf_set(0,(unsigned)xi,true);
        if(disable){voff|=mask;von&=~mask;}else{von|=mask;voff&=~mask;}
      }else if(!bit)unknown=true;
      if(!end)break;
      s=end+1;
    }
  }while(p_accept(p,","));
  p_expect(p,")");
  if(!(on|off|von|voff))return; /* retain existing handling of unrelated target strings */
  if(unknown)fe_error(w.loc,(on|off)&(FE_X64_AES|FE_X64_PCLMUL)?"unsupported option combined with aes/pclmul target":"unsupported option combined with x86 vector target");
  FeAttrs target={.loc=w.loc,.target_on=on,.target_off=off,.vector_on=von,.vector_off=voff};fe_attr_merge(attrs,&target);
}
void fe_attr_ignored(Parser *p,Tok scope,Tok name) {
  const FeOptions *o=p->options;
  if(o&&o->no_attributes)return;
  bool error=o&&((o->pedantic_errors&&!scope.text) || (o->werror&&!o->quiet));
  if(scope.text){
    if(error)fe_semantic_error(name.loc,"'%s::%s' scoped attribute directive ignored [-Wattributes]",scope.text,name.text);
    else fe_warn(name.loc,"'%s::%s' scoped attribute directive ignored [-Wattributes]",scope.text,name.text);
  }else{
    if(error)fe_semantic_error(name.loc,"'%s' attribute ignored [-Wattributes]",name.text);
    else fe_warn(name.loc,"'%s' attribute ignored [-Wattributes]",name.text);
  }
}
/* Linkage attributes keep only the bytes of their string argument.
   A single plain ASCII token needs neither a string expression nor its
   array and element types. Use the usual parser for escapes, concatenation,
   UTF-8, nested expressions and any malformed or nonliteral argument. */
static const char *linkage_string(Parser *p,Tok first,const char *what) {
  if(!p->expression_depth && p->pos+1<p->len && fe_eq(p->toks[p->pos+1],")")){
    const char *start=first.text+1,*end=start;
    while((unsigned char)*end>=32 && (unsigned char)*end<127 && *end!='\\' && *end!='"')
      ++end;
    if(end!=start && *end=='"' && !end[1]){
      p->pos+=2;
      return fe_spell_save(start,end-start);
    }
  }
  Expr *e=p_assignment(p);p_expect(p,")");
  if(e->kind!=X_STRING||e->len<2||strlen(e->str_bytes)+1!=e->len)
    fe_error(first.loc,"%s requires a nonempty string without embedded NUL",what);
  for(size_t n=0;n+1<e->len;n++)if((unsigned char)e->str_bytes[n]<32||(unsigned char)e->str_bytes[n]==127)
    fe_error(first.loc,"control character in ELF %s name",what);
  return e->str_bytes;
}
void fe_attr_parse(Parser *p,FeAttrs **attrs,FeAttrKind kind,Tok name) {
  FeAttrs *a=attrs_at(attrs,name.loc);
  if(kind==ATTR_NORETURN){
    Tok open=p_peek(p);
    if(p_accept(p,"(")){
      fe_semantic_error(open.loc,"'%s' attribute does not take any arguments",name.text);
      p_skip_attr_args(p);
    }
    fe_attr_diag_ensure(a)->noreturn_at=name.loc;return;
  }
  if(kind==ATTR_FALLTHROUGH){
    Tok open=p_peek(p);
    if(p_accept(p,"(")){
      fe_semantic_error(open.loc,"'fallthrough' attribute does not take any arguments");
      p_skip_attr_args(p);return;
    }
    FeAttrDiag *dg=fe_attr_diag_ensure(a);
    if(dg->fallthrough_at.path)fe_warn(name.loc,"'fallthrough' attribute specified multiple times [-Wattributes]");
    else dg->fallthrough_at=name.loc;
    return;
  }
  if(kind==ATTR_CLEANUP){
    p_expect(p,"(");Tok callback=p_next(p);
    if(callback.kind!=T_IDENT)fe_error(callback.loc,"cleanup argument must name a function");
    p_expect(p,")");fe_attr_diag_ensure(a)->cleanup=callback;a->has_cleanup=true;return;
  }
  if(kind==ATTR_CONSTRUCTOR||kind==ATTR_DESTRUCTOR){
    const char *what=kind==ATTR_CONSTRUCTOR?"constructor":"destructor";
    uint64_t priority=65535;
    if(p_accept(p,"(")){
      Expr *e=p_assignment(p);uint64_t hi=0;
      if(!fe_is_integer(e->type)||!p_is_ice(e)||
         !p_try_integer_words(e,&priority,&hi)||hi||priority>65535)
        fe_error(e->loc,"%s priority must be an integer constant in [0, 65535]",what);
      p_expect(p,")");
      if(priority<=100&&(!p->options||!p->options->no_attributes))
        fe_warn(e->loc,"%s priorities from 0 to 100 are reserved for the implementation",what);
    }
    uint32_t *slot=kind==ATTR_CONSTRUCTOR?&a->ctor_priority:&a->dtor_priority;
    uint32_t encoded=(uint32_t)priority+1;
    if(*slot&&*slot!=encoded)fe_error(name.loc,"conflicting %s priorities",what);
    *slot=encoded;
    return;
  }
  if(kind==ATTR_GNU_CONST){
    /* GCC's const call promise need not change generated code. Keep its
       application separate from genuinely unrecognized scoped attributes. */
    if(p_accept(p,"("))p_skip_attr_args(p);
    if(!p->options||!p->options->no_attributes)fe_attr_diag_ensure(a)->gnu_const=name.loc;
    return;
  }
  if(kind==ATTR_SECTION||kind==ATTR_ALIAS||kind==ATTR_VISIBILITY){
    const char *what=kind==ATTR_SECTION?"section":kind==ATTR_ALIAS?"alias":"visibility";
    p_expect(p,"(");Tok first=p_peek(p);
    if(first.kind!=T_STRING||first.text[0]!='"')fe_error(first.loc,"%s name requires an ordinary string literal",what);
    const char *value=linkage_string(p,first,what);
    if(kind==ATTR_VISIBILITY){
      FeVisibility vis=!strcmp(value,"hidden")?FE_VIS_HIDDEN:
        !strcmp(value,"internal")?FE_VIS_INTERNAL:!strcmp(value,"protected")?FE_VIS_PROTECTED:
        !strcmp(value,"default")?FE_VIS_DEFAULT:FE_VIS_NONE;
      if(vis==FE_VIS_NONE)fe_error(first.loc,"unknown ELF visibility '%s'",value);
      if(a->visibility&&a->visibility!=vis)fe_error(first.loc,"conflicting ELF visibility attributes");
      a->visibility=vis;return;
    }
    const char **slot=kind==ATTR_SECTION?&a->section:&a->alias;
    if(*slot&&strcmp(*slot,value))fe_error(first.loc,"conflicting %s attribute names",what);
    *slot=value;return;
  }
  /* Preserve the original spelling for used/retain/weak diagnostics. */
  const char *flag=NULL;
  switch(kind){
  case ATTR_USED:          flag=name.text;a->used=true;break;
  case ATTR_RETAIN:        flag=name.text;a->retain=true;break;
  case ATTR_WEAK:          flag=name.text;a->weak=true;break;
  case ATTR_UNINITIALIZED: flag="uninitialized";a->uninitialized=true;break;
  case ATTR_RETURNS_TWICE: flag="returns_twice";a->returns_twice=true;break;
  case ATTR_GNU_INLINE:    flag="gnu_inline";a->gnu_inline=true;break;
  case ATTR_HOT:           flag="hot";a->heat|=FE_HEAT_HOT;break;
  case ATTR_COLD:          flag="cold";a->heat|=FE_HEAT_COLD;break;
  case ATTR_NOINLINE:      flag="noinline";a->noinline=true;break;
  case ATTR_ALWAYS_INLINE: flag="always_inline";a->always_inline=true;break;
  default:break;
  }
  if(flag){
    if(fe_eq(p_peek(p),"("))fe_error(name.loc,"%s takes no attribute arguments",flag);
    return;
  }
  if(kind==ATTR_NOIPA||kind==ATTR_MAYBE_UNUSED){
    if(p_accept(p,"(")){
      fe_semantic_error(name.loc,"'%s' attribute does not take any arguments",name.text);
      p_skip_attr_args(p);return;
    }
    if(kind==ATTR_NOIPA){
      fe_attr_diag_ensure(a)->noipa_at=name.loc;a->noipa=true;
    }else{
      a->maybe_unused=true;
      if(fe_eq(name,"maybe_unused")||fe_eq(name,"__maybe_unused__"))fe_attr_diag_ensure(a)->maybe_unused_at=name.loc;
    }
    return;
  }
  bool deprecated=kind==ATTR_DEPRECATED||kind==ATTR_LEGACY_DEPRECATED;
  const char *r=reason(p,name,kind==ATTR_LEGACY_DEPRECATED);
  if(!r)return;
  const char **slot=deprecated?&a->deprecated:&a->nodiscard;
  if(!*slot || (!**slot && *r)){
    *slot=r;
    if(kind==ATTR_NODISCARD)fe_attr_diag_ensure(a)->nodiscard_at=name.loc;
    else fe_attr_diag_ensure(a)->deprecated_at=name.loc;
  }
}
void fe_attr_merge(FeAttrs **out,FeAttrs *a) {
  if(!a)return;
  FeAttrs *d=attrs_at(out,a->loc);
  const FeAttrDiag *ad=a->diag;
  if(ad){
    FeAttrDiag *dd=fe_attr_diag_ensure(d);
    if(ad->gnu_const.path)dd->gnu_const=ad->gnu_const;
    if(ad->noreturn_at.path)dd->noreturn_at=ad->noreturn_at;
    if(ad->noipa_at.path){dd->noipa_at=ad->noipa_at;d->noipa=true;}
    if(ad->fallthrough_at.path)dd->fallthrough_at=ad->fallthrough_at;
    if(ad->cleanup.text){dd->cleanup=ad->cleanup;d->has_cleanup=true;}
    if(ad->maybe_unused_at.path)dd->maybe_unused_at=ad->maybe_unused_at;
  }
  if(a->deprecated && (!d->deprecated || !*d->deprecated)){
    d->deprecated=a->deprecated;
    if(ad)fe_attr_diag_ensure(d)->deprecated_at=ad->deprecated_at;
  }
  if(a->nodiscard && (!d->nodiscard || !*d->nodiscard)){
    d->nodiscard=a->nodiscard;
    if(ad)fe_attr_diag_ensure(d)->nodiscard_at=ad->nodiscard_at;
  }
  d->vector_on=(d->vector_on&~a->vector_off)|a->vector_on;
  d->vector_off=(d->vector_off&~a->vector_on)|a->vector_off;
  d->target_on=(d->target_on&~a->target_off)|a->target_on;
  d->target_off=(d->target_off&~a->target_on)|a->target_off;
  d->packed|=a->packed;d->heat|=a->heat;
  d->maybe_unused|=a->maybe_unused;d->used|=a->used;d->retain|=a->retain;d->weak|=a->weak;d->always_inline|=a->always_inline;d->noinline|=a->noinline;d->gnu_inline|=a->gnu_inline;d->uninitialized|=a->uninitialized;d->returns_twice|=a->returns_twice;
  d->noipa|=a->noipa;d->has_cleanup|=a->has_cleanup;
  if(a->ctor_priority){
    if(d->ctor_priority&&d->ctor_priority!=a->ctor_priority)
      fe_error(a->loc,"conflicting constructor priorities");
    d->ctor_priority=a->ctor_priority;
  }
  if(a->dtor_priority){
    if(d->dtor_priority&&d->dtor_priority!=a->dtor_priority)
      fe_error(a->loc,"conflicting destructor priorities");
    d->dtor_priority=a->dtor_priority;
  }
  if(a->visibility){
    if(d->visibility&&d->visibility!=a->visibility)
      fe_error(a->loc,"conflicting ELF visibility attributes");
    d->visibility=a->visibility;
  }
  if(a->alias){
    if(d->alias&&strcmp(d->alias,a->alias))fe_error(a->loc,"conflicting alias targets '%s' and '%s'",d->alias,a->alias);
    d->alias=a->alias;
  }
  if(a->section){
    if(d->section&&strcmp(d->section,a->section))fe_error(a->loc,"conflicting section attribute names '%s' and '%s'",d->section,a->section);
    d->section=a->section;
  }
}
static void attr_appertainment(Parser *p,SrcLoc at,const char *name,const char *rule,FeAttrTarget target) {
  const FeOptions *o=p->options;
  if(o&&o->no_attributes)return;
  if(target==ATTR_TYPE_ONLY||target==ATTR_STATEMENT){
    fe_attr_ignored(p,(Tok){0},(Tok){.text=name,.loc=at});
    return;
  }
  if(o&&(o->pedantic_errors||(o->werror&&!o->quiet)))
    fe_semantic_error(at,"'%s' attribute %s [-Wattributes]",name,rule);
  else fe_warn(at,"'%s' attribute %s [-Wattributes]",name,rule);
}
void fe_attr_validate(Parser *p,FeAttrs *a,FeAttrTarget target) {
  if(!a)return;
  FeAttrDiag *dg=a->diag;
  if(dg&&dg->fallthrough_at.path&&target!=ATTR_NULL_STATEMENT){
    SrcLoc at=dg->fallthrough_at;
    if(target==ATTR_FILE_ATTR_DECL){
      const FeOptions *o=p->options;
      if(!o||!o->no_attributes){
        if(o&&(o->pedantic_errors||(o->werror&&!o->quiet)))
          fe_semantic_error(at,"'fallthrough' attribute at top level [-Wattributes]");
        else fe_warn(at,"'fallthrough' attribute at top level [-Wattributes]");
      }
    }else fe_attr_ignored(p,(Tok){0},(Tok){.text="fallthrough",.loc=at});
    dg->fallthrough_at=(SrcLoc){0};
  }
  if(target==ATTR_FILE_ATTR_DECL||target==ATTR_NULL_STATEMENT)target=ATTR_STATEMENT;
  if(dg&&dg->noipa_at.path&&target!=ATTR_FUNCTION){
    if(!p->options||!p->options->no_attributes)
      fe_warn(dg->noipa_at,"'noipa' attribute ignored [-Wattributes]");
    dg->noipa_at=(SrcLoc){0};a->noipa=false;
  }
  if(dg&&dg->gnu_const.path&&target!=ATTR_FUNCTION)
    fe_warn(dg->gnu_const,"'const' attribute ignored [-Wattributes]");
  if(target!=ATTR_FUNCTION)a->heat=FE_HEAT_NONE;
  if((a->target_on||a->target_off||a->vector_on||a->vector_off) && target!=ATTR_FUNCTION)
    fe_error(a->loc,"aes/pclmul target requires a function declaration");
  if(a->gnu_inline && target!=ATTR_FUNCTION)
    fe_error(a->loc,"gnu_inline requires a function declaration");
  if((a->ctor_priority||a->dtor_priority)&&target!=ATTR_FUNCTION)
    fe_error(a->loc,"constructor and destructor attributes require a function declaration");
  if(a->returns_twice && target!=ATTR_FUNCTION)
    fe_error(a->loc,"returns_twice requires a function declaration");
  if(a->has_cleanup&&dg&&dg->cleanup.text&&target!=ATTR_OBJECT)fe_warn(dg->cleanup.loc,"cleanup attribute ignored on non-object declaration [-Wattributes]");
  if(a->uninitialized && target!=ATTR_OBJECT)
    fe_error(a->loc,"uninitialized attribute requires an automatic object");
  if((a->used||a->retain) && target!=ATTR_FUNCTION && target!=ATTR_OBJECT)
    fe_error(a->loc,"used and retain require a function or static-storage object declaration");
  if((a->weak||a->alias) && target!=ATTR_FUNCTION && target!=ATTR_OBJECT)
    fe_error(a->loc,"weak and alias require a function or object declaration");
  /* The ELF visibility of the named data/function declaration is not
     a property of its C-compatible type. */
  if(a->visibility && target!=ATTR_FUNCTION && target!=ATTR_OBJECT)
    fe_error(a->loc,"visibility requires a function or object declaration");
  if(a->section && target!=ATTR_FUNCTION && target!=ATTR_OBJECT)
    fe_error(a->loc,"section requires a function or static-storage object declaration");
  if(a->nodiscard && target!=ATTR_FUNCTION && target!=ATTR_TAG_DEF){
    attr_appertainment(p,dg?dg->nodiscard_at:a->loc,"nodiscard",
      "can only be applied to functions or to structure, union or enumeration types",target);
    a->nodiscard=NULL;
  }
  if(dg&&dg->noreturn_at.path&&target!=ATTR_FUNCTION){
    attr_appertainment(p,dg->noreturn_at,"noreturn","can only be applied to functions",target);
    dg->noreturn_at=(SrcLoc){0};
  }
  if(a->deprecated && (target==ATTR_LABEL || target==ATTR_TYPE_ONLY || target==ATTR_STATEMENT)){
    fe_attr_ignored(p,(Tok){0},(Tok){.text="deprecated",.loc=dg?dg->deprecated_at:a->loc});
    a->deprecated=NULL;if(dg)dg->deprecated_at=(SrcLoc){0};
  }
  if(a->maybe_unused && (target==ATTR_TYPE_ONLY || target==ATTR_STATEMENT)){
    SrcLoc where=dg&&dg->maybe_unused_at.path?dg->maybe_unused_at:a->loc;
    fe_attr_ignored(p,(Tok){0},(Tok){.text="maybe_unused",.loc=where});
    a->maybe_unused=false;if(dg)dg->maybe_unused_at=(SrcLoc){0};
  }
}
void fe_attr_deprecated(Parser *p,FeAttrs *a,Tok use) {
  if(a && a->deprecated && fe_attr_enabled(p->options,FE_DEPRECATED))
    fe_group_warn(use.loc,p->options?p->options->deprecated_decl_severity:0,
                  "'%s' is deprecated%s%s [-Wdeprecated-declarations]",use.text,
            *a->deprecated?": ":"",a->deprecated);
}
FeAttrs *fe_tag_attrs(const Type *t) {
  if(!fe_type_is_tag(t)||!t->tag)return NULL;
  const Type *canon=t->tag->identity?t->tag->identity:t;
  return canon->tag?canon->tag->attrs:t->tag->attrs;
}
/* Capture the diagnostic at the call site. A later redeclaration can
   change the callee's attributes, but cannot change this snapshot. */
struct FeNoDiscard {
  const char *reason;
  SrcLoc declaration;
  bool from_type;
};
void fe_attr_call(Parser *p,Expr *call,const Expr *callee) {
  /* Direct designators survive ordinary function-to-pointer conversion,
     the explicit address operator and dereference of that same designator. */
  while(callee && (callee->kind==X_CAST || callee->kind==X_ADDR || callee->kind==X_DEREF))
    callee=callee->a;
  Var *direct=callee&&callee->kind==X_VAR&&callee->var->kind==V_FUNCTION?callee->var:NULL;
  FeAttrs *da=direct?fe_var_attrs(direct):NULL;
  const char *reason=da?da->nodiscard:NULL;
  bool from_type=!reason;
  if(from_type){
    FeAttrs *a=fe_tag_attrs(call->type);
    if(a)reason=a->nodiscard;
  }
  if(reason){
    if(p)++p->nodiscard_calls;
    FeNoDiscard *record=fe_ast_alloc(sizeof *record);
    *record=(FeNoDiscard){reason,direct?direct->loc:(SrcLoc){0},from_type};
    call->nodiscard=record;
  }
}

static void check_stmts(Stmt *s);
static void check_expr(Expr *e,bool discarded);
static void check_vm(Type *t) {
  for(;t && (t->kind==TY_ARRAY || t->kind==TY_PTR);t=t->base)
    check_expr(fe_type_vla_count(t),false);
}
static void check_expr(Expr *e,bool discarded) {
  if(!e)return;
  switch(e->kind){
  case X_CALL:
    if(discarded && e->type->kind!=TY_VOID && e->nodiscard) {
      const char *r=e->nodiscard->reason;
      if(e->nodiscard->from_type){
        const Type *t=e->type;
        const char *kind=t->kind==TY_STRUCT?"struct":t->kind==TY_UNION?"union":"enum";
        const char *tn=fe_type_tag_name(t);
        fe_warn(e->loc,"ignoring return value of type '%s %s' from nodiscard call%s%s",
                tn?kind:"anonymous",tn?tn:kind,*r?": ":"",r);
      }else
        fe_warn(e->loc,"ignoring return value of nodiscard call%s%s",*r?": ":"",r);
      if(e->nodiscard->declaration.path)fe_note(e->nodiscard->declaration,"declared here");
    }
    check_expr(e->a,false);
    for(Expr *arg=e->b;arg;arg=arg->next)check_expr(arg,false);
    return;
  case X_COMMA:
    check_expr(e->a,true);check_expr(e->b,discarded);return;
  case X_COND:
    check_expr(e->a,false);
    if(e->b!=e->a)check_expr(e->b,discarded);
    check_expr(e->c,discarded);return;
  case X_STMT_EXPR:
    check_stmts(e->statements);check_expr(e->a,discarded);return;
  case X_X64_CARRY:case X_INIT_LIST:
    for(Expr *child=e->a;child;child=child->next)check_expr(child,false);
    return;
  case X_CAST: case X_VLA_SIZE: check_vm(e->of_type);break;
  default:break;
  }
  /* Explicit (void) casts consume their direct operand for this warning.
     A comma nested in that operand may separately discard its left side. */
  check_expr(e->a,false);check_expr(e->b,false);check_expr(fe_expr_c(e),false);
}
static void check_stmts(Stmt *s) {
  for(;s;s=s->next){
    if(s->kind==S_DECL && s->var) {
      check_vm(s->var->type);
      check_expr(s->var->initializer,false);
    }
    const FeAsm *as=fe_stmt_assembly(s);
    if(as){
      for(FeAsmArg *a=as->inputs;a;a=a->next)check_expr(a->expr,false);
      for(FeAsmArg *a=as->outputs;a;a=a->next)check_expr(a->expr,false);
    }
    check_expr(s->expr,s->kind==S_EXPR);
    check_expr(fe_stmt_step(s),s->kind==S_FOR);
    check_stmts(fe_stmt_initial(s));check_stmts(s->body);check_stmts(fe_stmt_other(s));
  }
}
void fe_attr_discarded(Parser *p,Stmt *s) {
  if((!p->options||!p->options->quiet)&&fe_attr_enabled(p->options,FE_UNUSED_RESULT))check_stmts(s);
}
void fe_attr_value(Parser *p,Expr *e) {
  if((!p->options||!p->options->quiet)&&fe_attr_enabled(p->options,FE_UNUSED_RESULT))check_expr(e,false);
}
