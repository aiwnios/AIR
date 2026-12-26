/* Typed scalar C23 module adapter.  CIR owns storage, source signatures,
 * and linker symbol metadata; translate() owns the actual function lowering.
 * LLVM owns native addresses and the final SysV ABI, not AIR's ELF GOT cells.
 * No opaque native address or inferred machine-slot signature crosses this
 * boundary.  Never use the legacy CIR writer as a fallback. */
/* The common AIR/LLVM body emitter walks dynamically sized blocks. The old
 * 256-block limit came from the direct CIR exporter's fixed dominator bitmap,
 * not the AIR path. Keep a bounded source profile (including instruction and
 * frame caps) and reserve room for at most one split false edge per block. */
enum { CL_MAX_ARGS=64, CL_MAX_BLOCKS=4096, CL_MAX_IDS=32768,
       CL_MAX_SWITCH_CASES=4096, CL_MAX_SWITCH_TOTAL=32768,
       CL_MAX_SYMBOLS=8192, CL_MAX_FRAME=1024*1024, CL_MAX_NAME=192 };
_Static_assert(CL_MAX_BLOCKS <= AIR_MAX_BLOCKS/2, "CIR branch expansion exceeds AIR block limit");
_Static_assert(CL_MAX_SWITCH_TOTAL <= AIR_MAX_VALUES && CL_MAX_SWITCH_CASES <= CL_MAX_SWITCH_TOTAL,
               "CIR switch table exceeds AIR allocation budget");
typedef struct {
  const char *name;
  const CirFn *def;
  AirLlvmCSignature sig;
  AirLlvmCType params[CL_MAX_ARGS];
  bool referenced, typed;
} CLFunction;
typedef struct {const char *name;const CirFn *owner;CirId block;unsigned air_block;} CLLabel;
typedef struct {const CirData *data;const CirFn *owner;} CLLabelTable;
typedef struct {
  const CirModule *m;
  CLLabel *labels;size_t nlabels;
  CLLabelTable *tables;size_t ntables;
  CLFunction *funcs;
  size_t nfuncs;
  Fn *fn;
  /* A call signature contains *actual* source argument types. Keep a
   * private scratch record valid for the duration of one emit callback;
   * a variadic declaration retains only its fixed prefix in CLFunction. */
  AirLlvmCSignature call_sig;
  AirLlvmCType call_params[CL_MAX_ARGS];
  AirLlvmCType call_flat_params[CL_MAX_ARGS];
  AirLlvmCSignature call_flat;
} CLModule;

static bool cl_prefix(const char *s,const char *prefix){return s&&!strncmp(s,prefix,strlen(prefix));}
static bool cl_name(const char *s,bool internal,char *out,size_t cap){
  if(!s||!*s||cl_prefix(s,"llvm.")||cl_prefix(s,".air.llvm.local.")||!strcmp(s,CIR_X64_CLEAR_CACHE))return false;
  const char *prefix=cl_prefix(s,".L")?".air.llvm.local.":"";
  if(*prefix&&!internal)return false;
  if(*s>='0'&&*s<='9')return false;
  for(const unsigned char *p=(const unsigned char *)s;*p;p++)
    if(!((*p>='a'&&*p<='z')||(*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9')||*p=='_'||*p=='.'||*p=='$'))return false;
  int n=snprintf(out,cap,"%s%s",prefix,s);
  return n>0&&(size_t)n<cap;
}
static bool cl_fn_visibility(const CirModule *m,const char *s,bool internal,
                             AirLlvmCVisibility *out){
  const CirVisibility *v=cir_symbol_visibility(m,s);
  if(!v){*out=AIR_LLVM_C_VIS_DEFAULT;return true;}
  if(v->weak_undefined)return false;
  switch(v->visibility){
  case FE_VIS_NONE:case FE_VIS_DEFAULT:*out=AIR_LLVM_C_VIS_DEFAULT;break;
  case FE_VIS_HIDDEN:*out=AIR_LLVM_C_VIS_HIDDEN;break;
  case FE_VIS_PROTECTED:*out=AIR_LLVM_C_VIS_PROTECTED;break;
  default:return false; /* ELF STV_INTERNAL has no direct LLVM spelling. */
  }
  return !internal||*out==AIR_LLVM_C_VIS_DEFAULT;
}
/* Top-level cv qualifications do not change a fixed prototype's ABI, but
 * reject atomic/segmented/aggregate/extended scalar carriers in this pilot. */
#define CL_BODY_F80 ((AirLlvmCType)255)
static bool cl_type(CirType t,bool voidok,bool abi,AirLlvmCType *out){
  if(llvm_i128_type(t)){*out=uns(t)?AIR_LLVM_C_U128:AIR_LLVM_C_I128;return true;}
  if(llvm_ext_type(t)&&!abi){*out=CL_BODY_F80;return true;}
  if(t.abi||(t.flags&~(CIR_UNSIGNED|CIR_BOOL|CIR_VOLATILE)))return false;
  if(t.kind==CIR_VOID){if(!voidok||t.bits||t.size||t.flags)return false;*out=AIR_LLVM_C_VOID;return true;}
  if(t.kind==CIR_PTR){if(t.bits!=64||t.size!=8||(t.flags&CIR_BOOL)||(abi&&t.align!=8))return false;*out=AIR_LLVM_C_PTR;return true;}
  if(t.kind==CIR_FLOAT){
    if((t.flags&(CIR_UNSIGNED|CIR_BOOL))||!(t.bits==32||t.bits==64)||t.bits!=8*t.size||(abi&&t.align!=t.size))return false;
    *out=t.bits==32?AIR_LLVM_C_F32:AIR_LLVM_C_F64;return true;
  }
  if(t.kind!=CIR_INT||(abi&&t.align!=t.size))return false;
  if(t.flags&CIR_BOOL){if(t.bits!=1||t.size!=1)return false;*out=AIR_LLVM_C_BOOL;return true;}
  if(t.bits!=8*t.size)return false;
  bool u=(t.flags&CIR_UNSIGNED)!=0;
  switch(t.bits){
  case 8:*out=u?AIR_LLVM_C_U8:AIR_LLVM_C_I8;return true;
  case 16:*out=u?AIR_LLVM_C_U16:AIR_LLVM_C_I16;return true;
  case 32:*out=u?AIR_LLVM_C_U32:AIR_LLVM_C_I32;return true;
  case 64:*out=u?AIR_LLVM_C_U64:AIR_LLVM_C_I64;return true;
  default:return false;
  }
}
static bool cl_abi_type(CirType t,uint32_t shape,bool voidok,AirLlvmCType *out){
  if(t.kind!=CIR_AGG)return cl_type(t,voidok,true,out)&&shape==CIR_LLVM_SHAPE_NONE;
  AirLlvmCType ct=(AirLlvmCType)shape;unsigned tag=air_lc_tag(ct);
  if(tag==AIR_LC_REG||tag==AIR_LC_MEM){
    if(air_lc_size(ct)!=t.size||air_lc_align(ct)!=t.align||!air_llvm_c_type_name(ct))return false;
    if(tag==AIR_LC_MEM){if(t.abi||t.flags!=CIR_BY_MEMORY)return false;}
    else{
      unsigned lo=air_lc_piece(ct,0),hi=air_lc_piece(ct,1);
      unsigned abi=lo>=AIR_LC_V16I8?AIR_ABI_SSE128:air_lc_piece_class(lo)|(air_lc_piece_class(hi)<<2);
      if(t.flags||t.abi!=abi)return false;
    }
    *out=ct;return true;
  }
  if(t.size!=16||t.align!=8||t.abi!=(AIR_ABI_INTEGER|(AIR_ABI_INTEGER<<2))||t.flags)return false;
  switch(shape){
  case CIR_LLVM_SHAPE_PAIR:*out=AIR_LLVM_C_PAIR;return true;
  case CIR_LLVM_SHAPE_I64_I32:*out=AIR_LLVM_C_I64_I32;return true;
  case CIR_LLVM_SHAPE_PTR_I32:*out=AIR_LLVM_C_PTR_I32;return true;
  default:return false;
  }
}
static const uint32_t *cl_call_shapes(const CLModule *x,const CirInst *i){
  uint32_t id=i->call?i->call->llvm_shape_index:0;
  if(!id||id>x->m->llvm_ncall_shapes)return NULL;
  const CirLLVMCallShape *s=x->m->llvm_call_shapes+id-1;
  return s->count==cir_nargs(i)+1?s->shapes:NULL;
}
static bool cl_signature(CLFunction *s,CirType result,const CirType *p,size_t n,bool variadic,const uint32_t *shape){
  AirLlvmCType r,params[CL_MAX_ARGS];
  if(n>CL_MAX_ARGS||(n&&!p)||!cl_abi_type(result,shape?shape[0]:0,true,&r))return false;
  for(size_t j=0;j<n;j++)if(!cl_abi_type(p[j],shape?shape[j+1]:0,false,params+j))return false;
  if(s->typed){
    /* Wider signedness is still verified from source rather than guessed. */
    if(s->sig.result!=r||s->sig.argc!=n||s->sig.variadic!=variadic)return false;
    for(size_t j=0;j<n;j++)if(s->params[j]!=params[j])return false;
    return true;
  }
  s->sig=(AirLlvmCSignature){.result=r,.params=s->params,.argc=(unsigned)n,
    .fixed_argc=variadic?(unsigned)n:0,.variadic=variadic};
  if(n)memcpy(s->params,params,n*sizeof(*params));
  AirLlvmCSignature flat;AirLlvmCType physical[CL_MAX_ARGS];
  if(!air_llvm_c_flatten_signature(&s->sig,&flat,physical))return false;
  s->typed=true;
  return true;
}
static CLFunction *cl_find(CLModule *x,const char *s){
  if(s)for(size_t n=0;n<x->nfuncs;n++)if(!strcmp(s,x->funcs[n].name))return x->funcs+n;
  return NULL;
}
static bool cl_data(const CirModule *m,const char *s,bool *internal){
  if(!s)return false;
  for(size_t n=0;n<m->ndata;n++)if(!strcmp(s,m->data[n].name)){*internal=m->data[n].internal;return true;}
  for(size_t n=0;n<m->llvm_external_objects.len;n++)if(!strcmp(s,m->llvm_external_objects.data[n])){*internal=false;return true;}
  return false;
}
static AirLlvmCInlinePolicy cl_inline_policy(const CirModule *m,const char *name){
  size_t lo=0,hi=m->llvm_ninline_attrs;
  while(lo<hi){
    size_t mid=lo+(hi-lo)/2;
    if(strcmp(m->llvm_inline_attrs[mid].name,name)<0)lo=mid+1;else hi=mid;
  }
  if(lo==m->llvm_ninline_attrs||strcmp(m->llvm_inline_attrs[lo].name,name))
    return AIR_LLVM_C_INLINE_NONE;
  switch(m->llvm_inline_attrs[lo].policy){
  case CIR_LLVM_INLINE_ALWAYS:return AIR_LLVM_C_INLINE_ALWAYS;
  case CIR_LLVM_INLINE_NEVER:return AIR_LLVM_C_INLINE_NEVER;
  default:return (AirLlvmCInlinePolicy)-1;
  }
}
static const char *cl_definition_error(const CirFn *f,const char *reason){
  static _Thread_local char message[384];
  snprintf(message,sizeof message,"definition '%.*s': %s (blocks=%zu, ids=%u, params=%zu)",
           160,f->name,reason,f->len,f->next_id,f->nparams);
  return message;
}
#include "cir_air_llvm_labels.inc"
static const char *cl_fn_sig(CLModule *x,CLFunction *s){
  if(s->typed)return NULL;
  char name[CL_MAX_NAME];bool internal=s->def&&s->def->internal,object;
  AirLlvmCVisibility visibility;
  if(!cl_name(s->name,internal,name,sizeof name)||!cl_fn_visibility(x->m,s->name,internal,&visibility)||cl_data(x->m,s->name,&object))
    return "unsupported or conflicting function symbol";
  const CirFn *f=s->def;
  AirLlvmCInlinePolicy policy=cl_inline_policy(x->m,s->name);
  if(policy!=AIR_LLVM_C_INLINE_NONE&&policy!=AIR_LLVM_C_INLINE_ALWAYS&&policy!=AIR_LLVM_C_INLINE_NEVER)
    return "invalid source function inlining policy";
  /* An attribute without a definition cannot be validated at this ABI
     boundary; never pretend the policy survived an unresolved extern call.
     Fully source-inlined helpers with no residual symbol need no attribute. */
  if(!f&&policy!=AIR_LLVM_C_INLINE_NONE)
    return "AIR LLVM requires an admitted definition for always_inline/noinline";
  if(f){
    if(f->weak||f->has_alloca||f->ms_abi||f->gnu_setjmp||f->section||f->retain||f->noipa||
       (f->noinline!=(policy==AIR_LLVM_C_INLINE_NEVER))||f->alignment>1||f->x64_isa)
      return cl_definition_error(f,"unsupported definition linkage, attribute or ABI state in AIR scalar module");
    if(!f->len||f->len>CL_MAX_BLOCKS||!f->next_id||f->next_id>CL_MAX_IDS)
      return cl_definition_error(f,"definition exceeds AIR scalar module bounds");
    if(!cl_signature(s,f->result,f->params,f->nparams,f->variadic,f->llvm_shapes))
      return cl_definition_error(f,"unsupported definition result or parameter ABI in AIR scalar module");
  }
  /* Verify every declaration of this spelling, not just the first sorted
   * prototype, and never reconstruct an undeclared call from AIR carriers. */
  const CirModule *m=x->m;
  bool seen_rt=false,rt=false;
  for(size_t n=0;n<m->llvm_nprototypes;n++){
    const CirLLVMPrototype *p=m->llvm_prototypes+n;
    if(strcmp(s->name,p->name))continue;
    if(p->unsupported)return p->unsupported;
    if((f&&p->returns_twice)||(seen_rt&&rt!=p->returns_twice))
      return "unsupported definition or inconsistent returns-twice declarations";
    seen_rt=true;rt=p->returns_twice;
    if(internal||!cl_signature(s,p->result,p->params,p->nparams,p->variadic,p->llvm_shapes))
      return "inconsistent C prototypes or unsupported scalar ABI";

  }
  if(!s->typed)return "missing source function prototype";
  s->sig.inline_policy=policy;
  s->sig.visibility=visibility;
  if(rt){
    /* Both independent lanes intentionally exclude aggregate returns-twice.
     * Enforce this on the logical source signature BEFORE flattening i64 words. */
    if(air_llvm_c_is_aggregate(s->sig.result)||air_llvm_c_is_i128(s->sig.result))return "unsupported aggregate/i128 returns-twice result";
    for(unsigned j=0;j<s->sig.argc;j++)
      if(air_llvm_c_is_aggregate(s->params[j])||air_llvm_c_is_i128(s->params[j]))return "unsupported aggregate/i128 returns-twice argument";
  }
  s->sig.returns_twice=rt;
  return NULL;
}
static const char *cl_address(CLModule *x,const char *s){
  CLFunction *fn=cl_find(x,s);
  if(fn){
    const char *why=cl_fn_sig(x,fn);
    if(why)return why;
    if(fn->sig.returns_twice)return "unsupported address of returns-twice function";
    fn->referenced=true;return NULL;
  }
  bool local=false;char name[CL_MAX_NAME];
  return cl_data(x->m,s,&local)&&cl_name(s,local,name,sizeof name)?NULL:"unclassified symbol address";
}
/* The source parser converts every fixed argument to its prototype
 * parameter type and applies default argument promotions to the tail.
 * CIR retains those types and an explicit NO_PROTOTYPE/VARIADIC flag;
 * neither AIR's physical carrier classes nor the callee pointer type can
 * reconstruct them. The exact fixed prefix also applies to an indirect
 * call from a source prototype; LLVM receives the full variadic type. */
static const char *cl_actual_signature(const CLModule *x,const CirInst *i,AirLlvmCSignature *sig,
                                       AirLlvmCType params[CL_MAX_ARGS]){
  bool variadic=cir_variadic(i),direct=i->sym!=NULL,rt=cir_returns_twice(i);
  unsigned allowed=CIR_CALL_VARIADIC|(direct?(CIR_CALL_PRIVATE_DIRECT|CIR_CALL_RETURNS_TWICE):0);
  if((i->call_flags&~allowed)||(direct?i->a:!i->a)||i->b||
     (rt&&(!direct||variadic))||(direct&&posit_runtime_name(i->sym)))
    return "unsupported scalar call prototype or attributes";
  size_t n=cir_nargs(i),fixed=cir_nfixed(i);
  const CirType *pt=cir_arg_types(i);
  if(n>CL_MAX_ARGS||fixed>n||(n&&(!pt||!cir_args(i)))||(!variadic&&fixed))
    return "invalid scalar source argument table";
  const uint32_t *shape=cl_call_shapes(x,i);
  AirLlvmCType result;
  if(!cl_abi_type(i->type,shape?shape[0]:0,true,&result))return "unsupported scalar or exact aggregate call result";
  for(size_t j=0;j<n;j++){
    if(!cl_abi_type(pt[j],shape?shape[j+1]:0,false,params+j))return "unsupported scalar or exact aggregate call argument";
    if(variadic&&j>=fixed&&!air_llvm_c_promoted_vararg(params[j]))
      return "unsupported promoted scalar variadic argument";
  }
  *sig=(AirLlvmCSignature){.result=result,.params=params,.argc=(unsigned)n,
     .fixed_argc=(unsigned)fixed,.variadic=variadic,.returns_twice=rt};
  AirLlvmCSignature flat;AirLlvmCType physical[CL_MAX_ARGS];
  if(!air_llvm_c_flatten_signature(sig,&flat,physical))return "unsupported aggregate/variadic or oversized physical call";
  return NULL;
}
static bool cl_match_decl(const AirLlvmCSignature *decl,const AirLlvmCSignature *call){
  if(decl->result!=call->result||decl->variadic!=call->variadic||
     decl->returns_twice!=call->returns_twice)return false;
  unsigned fixed=call->variadic?call->fixed_argc:call->argc;
  if(decl->argc!=fixed)return false;
  for(unsigned j=0;j<fixed;j++)if(decl->params[j]!=call->params[j])return false;
  return true;
}
static bool cl_argument_value_matches(AirLlvmCType actual,AirLlvmCType expected){
  /* CIR value normalization may reuse a wider signed/unsigned carrier.
   * Their ABI bit width is identical; narrow extension remains exact. */
  return (actual==AIR_LLVM_C_PTR&&air_llvm_c_is_aggregate(expected))||actual==expected||
    (actual==AIR_LLVM_C_I32&&expected==AIR_LLVM_C_U32)||
    (actual==AIR_LLVM_C_U32&&expected==AIR_LLVM_C_I32)||
    (actual==AIR_LLVM_C_I64&&expected==AIR_LLVM_C_U64)||
    (actual==AIR_LLVM_C_U64&&expected==AIR_LLVM_C_I64);
}
static const char *cl_validate_call(CLModule *x,const CirInst *i,
                                    const AirLlvmCType *values,size_t nvalues){
  AirLlvmCSignature call;AirLlvmCType params[CL_MAX_ARGS];
  const char *why=cl_actual_signature(x,i,&call,params);
  if(why)return why;
  if(!i->sym&&(i->a>=nvalues||values[i->a]!=AIR_LLVM_C_PTR))return "indirect callee must be a source pointer";
  for(unsigned j=0;j<call.argc;j++){
    CirId id=cir_arg(i,j);
    if(!id||id>=nvalues||!cl_argument_value_matches(values[id],params[j]))
      return "scalar call operand type differs from source signature";
  }
  if(!i->sym)return NULL;
  CLFunction *target=cl_find(x,i->sym);
  if(!target)return "call has no source prototype or definition";
  why=cl_fn_sig(x,target);
  if(why)return why;
  if(!cl_match_decl(&target->sig,&call))return "call signature differs from declared source prototype";
  target->referenced=true;
  return NULL;
}
/* A fixed byte copy is an effect on two addresses, not a C aggregate
 * value crossing the SysV ABI. CIR already has explicit pointer IDs and the
 * shared native lowering emits overlap-safe AIR_MEMCPY_SMALL. Keep the
 * ordinary bounded copy class here; larger fixed copies are represented by
 * a source-proven synthetic memmove-shaped call and lowered to the LLVM
 * intrinsic. Qualified copies still need separate semantics. */
static bool cl_copy_type(CirType t){
  return t.kind==CIR_AGG&&!(t.flags&~CIR_BY_MEMORY)&&
         t.size<=AIR_LLVM_C_MEMMOVE_MAX&&t.align&&t.align<=16&&!(t.align&(t.align-1));
}
static const char *cl_validate_body_values(CLModule *x,const CirFn *f,const AirLlvmCType *values){
  size_t frame=0,total=0,switch_cases=0;
  for(size_t b=0;b<f->len;b++){
    const CirBlock *blk=f->blocks+b;
    if(!blk->len||blk->len>CL_MAX_IDS-total)return "oversized CIR body";
    total+=blk->len;
    for(size_t k=0;k<blk->len;k++){
      const CirInst *i=blk->inst+k;AirLlvmCType type=AIR_LLVM_C_VOID;
      if(i->op!=CIR_COPY&&!cl_type(i->type,true,false,&type)&&
         !((i->op==CIR_PARAM||i->op==CIR_CALL)&&i->type.kind==CIR_AGG&&
           i->id&&values[i->id]==AIR_LLVM_C_PTR))
        return "unsupported non-scalar instruction type";
      const bool iw=air_llvm_c_is_i128(type);
      const bool aw=i->a&&i->a<f->next_id&&air_llvm_c_is_i128(values[i->a]);
      const bool bw=i->b&&i->b<f->next_id&&air_llvm_c_is_i128(values[i->b]);
      if(iw||aw||bw){
        const AirLlvmCType at=i->a&&i->a<f->next_id?values[i->a]:AIR_LLVM_C_VOID;
        const AirLlvmCType bt=i->b&&i->b<f->next_id?values[i->b]:AIR_LLVM_C_VOID;
        bool ai=at>=AIR_LLVM_C_BOOL&&at<=AIR_LLVM_C_U64,bi=bt>=AIR_LLVM_C_BOOL&&bt<=AIR_LLVM_C_U64;
        bool ti=type>=AIR_LLVM_C_BOOL&&type<=AIR_LLVM_C_U64;
        bool supported=false;
        switch(i->op){
        case CIR_PARAM:case CIR_CONST:supported=iw;break;
        case CIR_CALL:supported=iw&&!aw&&!bw;break;
        case CIR_LOAD:supported=iw&&at==AIR_LLVM_C_PTR;break;
        case CIR_STORE:supported=iw&&bw&&at==AIR_LLVM_C_PTR;break;
        case CIR_CAST:supported=(iw&&(aw||ai||at==AIR_LLVM_C_F32||at==AIR_LLVM_C_F64))||
                       (aw&&(ti||type==AIR_LLVM_C_F32||type==AIR_LLVM_C_F64));break;
        case CIR_ADD:case CIR_SUB:case CIR_MUL:case CIR_DIV:case CIR_MOD:case CIR_AND:case CIR_OR:case CIR_XOR:supported=iw&&aw&&bw;break;
        case CIR_SHL:case CIR_SHR:supported=(iw&&aw&&(bw||bi))||(ti&&ai&&bw);break;
        case CIR_NEG:case CIR_BNOT:supported=iw&&aw;break;
        case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:supported=ti&&aw&&bw;break;
        case CIR_BRANCH:case CIR_RETURN:supported=aw&&!bw;break;
        case CIR_OVERFLOW:supported=(aw||ai)&&(bw||bi)&&type==AIR_LLVM_C_BOOL;break;
        default:break;
        }
        if(!supported)return "unsupported typed i128 ABI or operation";
      }
      const bool ext=type==CL_BODY_F80&&i->op!=CIR_COPY;
      const bool aext=i->a&&i->a<f->next_id&&values[i->a]==CL_BODY_F80;
      const bool bext=i->b&&i->b<f->next_id&&values[i->b]==CL_BODY_F80;
      if(ext||aext||bext){
        bool supported=false;
        switch(i->op){
        case CIR_FCONST:supported=ext&&i->hi<=65535;break;
        case CIR_LOAD:supported=ext&&values[i->a]==AIR_LLVM_C_PTR;break;
        case CIR_STORE:supported=ext&&bext&&values[i->a]==AIR_LLVM_C_PTR;break;
        case CIR_CAST:supported=(ext&&(aext||(values[i->a]>=AIR_LLVM_C_BOOL&&values[i->a]<=AIR_LLVM_C_U64)||values[i->a]==AIR_LLVM_C_F32||values[i->a]==AIR_LLVM_C_F64))||
                  (aext&&((type>=AIR_LLVM_C_BOOL&&type<=AIR_LLVM_C_U64)||type==AIR_LLVM_C_F32||type==AIR_LLVM_C_F64));break;
        case CIR_ADD:case CIR_SUB:case CIR_MUL:case CIR_DIV:supported=ext&&aext&&bext;break;
        case CIR_NEG:supported=ext&&aext;break;
        case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:supported=!ext&&aext&&bext;break;
        case CIR_BRANCH:supported=aext&&!ext;break;
        default:break;
        }
        if(!supported)return "unsupported F80 ABI or operation";
      }
      switch(i->op){
      case CIR_PARAM:case CIR_CONST:case CIR_FCONST:case CIR_LOAD:case CIR_STORE:case CIR_CAST:
      case CIR_ADD:case CIR_SUB:case CIR_MUL:case CIR_DIV:case CIR_MOD:case CIR_SHL:case CIR_SHR:
      case CIR_AND:case CIR_OR:case CIR_XOR:case CIR_NEG:case CIR_BNOT:
      case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:case CIR_PTRADD:
      case CIR_PREFETCH: /* Optional hint dropped by CIR->AIR LLVM lowering. */
      case CIR_JUMP:case CIR_BRANCH:case CIR_RETURN:case CIR_UNREACHABLE:case CIR_SOURCE_UNREACHABLE:
        break;
      case CIR_LABEL_MARK:
        if(k||!b||!i->sym||i->a||i->b||i->id)return "invalid source label mark";
        break;
      case CIR_LABEL_ADDR:
        if(!i->id||i->a||i->b||!cl_label_ptr(i->type)||i->yes<=1||i->yes>f->len||
           !f->blocks[i->yes-1].len||f->blocks[i->yes-1].inst[0].op!=CIR_LABEL_MARK)
          return "invalid source label address";
        break;
      case CIR_INDIRECT_JUMP:
        if(i->id||!i->a||i->b||i->a>=f->next_id||values[i->a]!=AIR_LLVM_C_PTR)
          return "invalid computed goto operand";
        break;
      case CIR_ASM:
        if(!cir_llvm_reg_guard(i)||i->asm_data->ops[0].address>=f->next_id||
           values[i->asm_data->ops[0].address]!=AIR_LLVM_C_PTR)
          return "unsupported typed LLVM inline assembler";
        break;
      case CIR_OVERFLOW:{
        const CirCall *oc=i->call;AirLlvmCType dt;
        if(!i->a||!i->b||i->a>=f->next_id||i->b>=f->next_id||
           !oc||oc->nargs!=1||!oc->args||!oc->arg_types||!oc->args[0]||
           oc->args[0]>=f->next_id||values[oc->args[0]]!=AIR_LLVM_C_PTR||
           i->subop>C_OV_MUL||type!=AIR_LLVM_C_BOOL||
           oc->arg_types[0].kind!=CIR_INT||(oc->arg_types[0].flags&(CIR_VOLATILE|CIR_ATOMIC))||
           !cl_type(oc->arg_types[0],false,false,&dt)||
           (!aw&&!bw&&!air_llvm_c_is_i128(dt))||
           !(aw||(values[i->a]>=AIR_LLVM_C_BOOL&&values[i->a]<=AIR_LLVM_C_U64))||
           !(bw||(values[i->b]>=AIR_LLVM_C_BOOL&&values[i->b]<=AIR_LLVM_C_U64)))
          return "unsupported typed i128 overflow operation";
        break;
      }
      case CIR_COPY:
        if(!cl_copy_type(i->type)||i->id||!i->a||!i->b||
           i->a>=f->next_id||i->b>=f->next_id||
           values[i->a]!=AIR_LLVM_C_PTR||values[i->b]!=AIR_LLVM_C_PTR)
          return "unsupported bounded aggregate memory copy";
        break;
      case CIR_VA_START:
        if(!f->variadic||!i->a||i->b||i->id)return "invalid va_start";
        break;
      case CIR_VA_COPY:case CIR_VA_END:
        if(!i->a||i->id||((i->op==CIR_VA_COPY)!=!!i->b))return "invalid variadic cursor operation";
        break;
      case CIR_VA_ARG:
        if(!i->id||!i->a||i->b||!i->va_type||!cir_va_scalar_kind(*i->va_type))
          return "unsupported semantic scalar va_arg type";
        break;
      case CIR_LOCAL:
        if(!i->imm||i->imm>CL_MAX_FRAME-frame||!i->hi||i->hi>16||(i->hi&(i->hi-1)))return "unsupported local frame size/alignment";
        frame+=(size_t)i->imm;break;
      case CIR_TLS_ADDR:return "unsupported thread-local (TLS) address";
      case CIR_SYMBOL:{const char *why=cl_address(x,i->sym);if(why)return why;break;}
      case CIR_CALL:{const char *why=cl_validate_call(x,i,values,f->next_id);if(why)return why;break;}
      case CIR_SWITCH:{
        const CirSwitch *d=i->dispatch;
        /* Ordinary one-key cases are already dynamically allocated in shared
         * CIR and AIR. Bound both the individual table and total records;
         * retain exact source key/target validation before any allocation. */
        if(!d||!d->cases||!d->count||d->count>CL_MAX_SWITCH_CASES||
           d->count>CL_MAX_SWITCH_TOTAL-switch_cases||
           !d->fallback||d->fallback>f->len||!i->a||i->a>=f->next_id||i->b||
           values[i->a]<AIR_LLVM_C_BOOL||values[i->a]>AIR_LLVM_C_U64)
          return "unsupported or oversized switch table";
        uint64_t prev=0;
        for(size_t j=0;j<d->count;j++){
          const CirSwitchCase *cs=d->cases+j;
          if(cs->span)return "unsupported switch range";
          uint64_t key=cir_switch_order(cs->key);
          if(!cs->target||cs->target>f->len||(j&&key<=prev))
            return "invalid or duplicate switch case";
          prev=key;
        }
        switch_cases+=d->count;
        break;
      }
      default:return "operation unsupported by CIR-to-AIR LLVM scalar module";
      }
    }
  }
  return NULL;
}
static const char *cl_validate_body(CLModule *x,const CirFn *f){
  /* Build an exact bounded CIR value-type view before validating calls.
   * Blocks need not be ordered by dominance in the source CFG. */
  AirLlvmCType *values=calloc(f->next_id,sizeof(*values));
  if(!values)return "out of memory validating scalar CIR call operands";
  const char *why=NULL;
  for(size_t b=0;b<f->len&&!why;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(!i->id)continue;
    if(i->id>=f->next_id){why="invalid CIR value ID";break;}
    if(cl_type(i->type,true,false,values+i->id))continue;
    AirLlvmCType aggregate;uint32_t shape=0;
    if(i->op==CIR_PARAM&&i->imm<f->nparams&&f->llvm_shapes)shape=f->llvm_shapes[i->imm+1];
    if(i->op==CIR_CALL){const uint32_t *s=cl_call_shapes(x,i);if(s)shape=s[0];}
    if((i->op!=CIR_PARAM&&i->op!=CIR_CALL)||!cl_abi_type(i->type,shape,false,&aggregate)||
       !air_llvm_c_is_aggregate(aggregate)){why="unsupported non-scalar instruction type";break;}
    values[i->id]=AIR_LLVM_C_PTR; /* exact source aggregate home address */
  }
  if(!why)why=cl_validate_body_values(x,f,values);
  if(!why)why=cl_validate_label_flow(x,f);
  free(values);return why;
}
static const char *cl_prepare(CLModule *x){
  const CirModule *m=x->m;char name[CL_MAX_NAME];
  if(m->llvm_ninline_attrs>CL_MAX_SYMBOLS||(m->llvm_ninline_attrs&&!m->llvm_inline_attrs))
    return "invalid source function inlining policy table";
  for(size_t j=0;j<m->llvm_ninline_attrs;j++){
    const CirLLVMInlineAttr *a=m->llvm_inline_attrs+j;
    if(!a->name||!*a->name||
       (a->policy!=CIR_LLVM_INLINE_ALWAYS&&a->policy!=CIR_LLVM_INLINE_NEVER)||
       (j&&strcmp(m->llvm_inline_attrs[j-1].name,a->name)>=0))
      return "invalid source function inlining policy table";
  }
  if(m->kernel_image||m->file_asm.len||m->nlinks)return "AIR LLVM scalar module does not support kernel, assembly, aliases or weak undefined symbols";
  if(m->len>CL_MAX_SYMBOLS||m->llvm_nprototypes>CL_MAX_SYMBOLS-m->len)return "too many function symbols";
  size_t capacity=m->len+m->llvm_nprototypes;
  x->funcs=calloc(capacity?capacity:1,sizeof *x->funcs);
  if(!x->funcs)return "out of memory preparing AIR LLVM module";
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];
    if(cl_find(x,f->name))return "duplicate function definition";
    CLFunction *s=x->funcs+x->nfuncs++;s->name=f->name;s->def=f;
  }
  for(size_t j=0;j<m->llvm_nprototypes;j++){
    const CirLLVMPrototype *p=m->llvm_prototypes+j;
    CLFunction *s=cl_find(x,p->name);
    if(!s){s=x->funcs+x->nfuncs++;s->name=p->name;}
  }
  for(size_t j=0;j<x->nfuncs;j++)if(x->funcs[j].def){
    const char *why=cl_fn_sig(x,x->funcs+j);if(why)return why;
  }
  const char *labels_why=cl_collect_labels(x);if(labels_why)return labels_why;
  for(size_t j=0;j<x->nfuncs;j++)if(x->funcs[j].def){
    const char *why=cl_validate_body(x,x->funcs[j].def);if(why){
      /* Preserve nested call target diagnostics in a separate buffer. */
      static _Thread_local char message[768];
      snprintf(message,sizeof message,"body '%.*s': %s",160,x->funcs[j].def->name,why);
      return message;
    }
  }
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=m->data+j;
    if(d->weak)return "unsupported weak global definition";
    if(d->tls)return "unsupported thread-local (TLS) storage";
    if(d->section)return "unsupported explicit global section";
    if(d->retain)return "unsupported retained global attribute";
    if(!cl_name(d->name,d->internal,name,sizeof name))return "unsupported global symbol name";
    for(size_t k=0;k<d->nrelocs;k++){
      if(cl_label_find(x,d->relocs[k].symbol)){
        if(!cl_label_table(x,d->name))return "invalid source label relocation owner";
      }else{
        const char *why=cl_address(x,d->relocs[k].symbol);if(why)return why;
      }
    }
  }
  for(size_t j=0;j<m->llvm_external_objects.len;j++)if(!cl_name(m->llvm_external_objects.data[j],false,name,sizeof name))return "unsupported external object symbol name";
  return NULL;
}
static AirLlvmSymKind cl_resolve_data(void *ctx,int id,int is_short,char *name,size_t n){
  CLModule *x=ctx;Names *names=x->fn->symbols;
  if(is_short||id<0||(unsigned)id>=names->len||names->data[id].cell)return AIR_LLVM_SYM_NONE;
  const char *s=names->data[id].name;CLFunction *f=cl_find(x,s);bool local=false;
  if(f){if(!f->typed||f->sig.returns_twice)return AIR_LLVM_SYM_NONE;local=f->def&&f->def->internal;}
  else if(!cl_data(x->m,s,&local))return AIR_LLVM_SYM_NONE;
  return cl_name(s,local,name,n)?AIR_LLVM_SYM_DIRECT:AIR_LLVM_SYM_NONE;
}
static const CirInst *cl_call_source(CLModule *x,const AirCall *call){
  const Fn *fn=x->fn;const AirFunction *f=&fn->f;
  size_t id=(size_t)(call-f->calls);
  if(id>=f->ncalls||id>=fn->llvm_call_cap||!fn->llvm_calls[id])return NULL;
  const CirInst *source=fn->llvm_calls[id];
  if(source->op==CIR_COPY){
    /* This record was attached at shared lowering only after checking the
     * exact two source-derived pointer operands. Recheck all ABI carriers,
     * the fixed count and the synthetic symbol before resolving it. */
    if(!cl_copy_type(source->type)||source->type.size<=AIR_SMALL_COPY_MAX||source->id||
       !source->a||!source->b||call->nargs!=3||call->is_short!=1||
       call->is_vararg||call->vararg_fixed||call->ret_f64||call->sysv_ret_abi||
       call->x64_ms_abi||call->x64_tls_gd||call->has_vargc_val||
       call->short_data_idx<0||(unsigned)call->short_data_idx>=fn->symbols->len||
       call->arg_start>f->ncall_args||f->ncall_args-call->arg_start<3)return NULL;
    const Sym *sym=fn->symbols->data+call->short_data_idx;
    if(sym->cell||strcmp(sym->name,"memmove"))return NULL;
    const AirCallArg *args=f->call_args+call->arg_start;
    for(unsigned j=0;j<3;j++)if(args[j].on_stack.size||args[j].is_f64||args[j].val>=f->nv||
       air_int_width(f->v[args[j].val].type)!=64)return NULL;
    const AirValue *n=f->v+args[2].val;
    return n->op==AIR_IMM&&n->imm==source->type.size?source:NULL;
  }
  if(source->op!=CIR_CALL)return NULL;
  if(call->is_vararg!=cir_variadic(source)||call->vararg_fixed!=cir_nfixed(source))return NULL;
  /* Scalar calls' source and physical counts coincide. Aggregate calls
   * are validated against the exact flattened signature by the callback
   * and the typed emitter's per-slot descriptor checks. */
  if(call->nargs!=cir_nargs(source)&&!cl_call_shapes(x,source))return NULL;
  if(!source->sym)return call->is_short?NULL:source;
  if(call->is_short!=1||call->short_data_idx<0||
     (unsigned)call->short_data_idx>=fn->symbols->len)return NULL;
  const Sym *sym=fn->symbols->data+call->short_data_idx;
  return sym->cell||strcmp(sym->name,source->sym)?NULL:source;
}
static AirLlvmSymKind cl_resolve_call(void *ctx,const AirCall *call,char *name,size_t n){
  CLModule *x=ctx;const CirInst *source=cl_call_source(x,call);
  if(source&&source->op==CIR_COPY){
    if(n<sizeof "memmove")return AIR_LLVM_SYM_NONE;
    memcpy(name,"memmove",sizeof "memmove");return AIR_LLVM_SYM_C_MEMMOVE;
  }
  CLFunction *target=source&&source->sym?cl_find(x,source->sym):NULL;
  return target&&target->typed&&cl_name(target->name,target->def&&target->def->internal,name,n)
    ?AIR_LLVM_SYM_DIRECT:AIR_LLVM_SYM_NONE;
}
static const AirLlvmCSignature *cl_call_sig(void *ctx,const AirCall *call,unsigned value){
  CLModule *x=ctx;const AirFunction *f=&x->fn->f;
  if(value>=f->nv||f->v[value].op!=AIR_CALL||f->v[value].aux<0||(unsigned)f->v[value].aux>=f->ncalls||f->calls+f->v[value].aux!=call)return NULL;
  const CirInst *source=cl_call_source(x,call);
  if(!source)return NULL;
  if(source->op==CIR_COPY){
    x->call_params[0]=AIR_LLVM_C_PTR;x->call_params[1]=AIR_LLVM_C_PTR;
    x->call_params[2]=AIR_LLVM_C_U64;
    x->call_sig=(AirLlvmCSignature){.result=AIR_LLVM_C_PTR,.params=x->call_params,.argc=3};
    return &x->call_sig;
  }
  if(cl_actual_signature(x,source,&x->call_sig,x->call_params))return NULL;
  if(source->sym){
    CLFunction *target=cl_find(x,source->sym);
    if(!target||!target->typed||!cl_match_decl(&target->sig,&x->call_sig))return NULL;
  }
  return air_llvm_c_flatten_signature(&x->call_sig,&x->call_flat,x->call_flat_params)?&x->call_flat:NULL;
}
static void cl_declare(FILE *o,const CLFunction *s){
  AirLlvmCSignature flat;AirLlvmCType params[CL_MAX_ARGS];
  if(!air_llvm_c_flatten_signature(&s->sig,&flat,params))return;
  const char *ext=air_llvm_c_ext_attr(flat.result);
  fputs("declare ",o);fputs(air_llvm_c_visibility_spelling(flat.visibility),o);
  if(*ext)fprintf(o,"%s ",ext);
  fprintf(o,"%s ",air_llvm_c_type_name(flat.result));cir_llvm_print_symbol(o,s->name);fputc('(',o);
  for(unsigned j=0;j<flat.argc;j++){
    if(j)fputs(", ",o);
    fprintf(o,"%s",air_llvm_c_type_name(params[j]));ext=air_llvm_c_ext_attr(params[j]);if(*ext)fprintf(o," %s",ext);
  }
  if(flat.variadic)fputs(flat.argc?", ...":"...",o);
  fprintf(o,")%s\n",flat.returns_twice?" returns_twice":"");
}
static const char *cl_function(FILE *out,CLModule *x,CLFunction *s,Names *names,AirCirArena *shared){
  const CirFn *c=s->def;char name[CL_MAX_NAME];
  if(!cl_name(c->name,c->internal,name,sizeof name))return "invalid function symbol";
  Fn f={.src=c,.module=x->m,.symbols=names,.target=CIR_TARGET_X86_64,.llvm_module=true,.shared_cir=shared};
  for(size_t b=0;b<c->len;b++)for(size_t k=0;k<c->blocks[b].len;k++){
    const CirInst *i=c->blocks[b].inst+k;
    f.llvm_call_cap+=i->op==CIR_CALL||(i->op==CIR_COPY&&i->type.size>AIR_SMALL_COPY_MAX);
  }
  if(f.llvm_call_cap&&!(f.llvm_calls=calloc(f.llvm_call_cap,sizeof *f.llvm_calls)))return "out of memory tracking CIR call boundaries";
  translate(&f);x->fn=&f;
  const char *why=NULL;
  if(f.f.frame_size<0||(unsigned)f.f.frame_size>CL_MAX_FRAME)why="lowered AIR frame exceeds scalar module limit";
  if(!why&&f.f.ncalls!=f.llvm_call_cap)why="AIR lowering changed or synthesized an unverified call boundary";
  for(unsigned j=0;!why&&j<f.f.ncalls;j++)if(!f.llvm_calls[j])why="unverified AIR call boundary";
  unsigned *targets=NULL,ntargets=0;
  for(size_t j=0;j<x->nlabels;j++)if(x->labels[j].owner==c)ntargets++;
  if(ntargets&&!(targets=malloc(ntargets*sizeof(*targets))))why="out of memory mapping AIR label blocks";
  if(!why&&ntargets){
    unsigned n=0;
    for(size_t j=0;j<x->nlabels;j++)if(x->labels[j].owner==c){
      CLLabel *l=x->labels+j;
      if(l->block<=1||l->block>c->len||f.blockmap[l->block]>=f.f.nb){why="invalid lowered source label block";break;}
      l->air_block=f.blockmap[l->block];targets[n++]=l->air_block;
    }
  }
  if(!why){
    AirLlvmCSignature sig=s->sig;sig.indirect_targets=targets;sig.nindirect_targets=ntargets;
    AirLlvmOptions opt={.fn_name=name,.is_internal=c->internal};
    AirLlvmCallbacks cb={.ctx=x,.resolve_data=cl_resolve_data,.resolve_call=cl_resolve_call};
    AirLlvmCSignature flat;AirLlvmCType params[CL_MAX_ARGS];
    if(!air_llvm_c_flatten_signature(&sig,&flat,params))why="invalid physical function ABI plan";
    else why=air_emit_llvm_c_fn(out,&f.f,&opt,&cb,&flat,cl_call_sig,x);
  }
  free(targets);x->fn=NULL;
  free(f.llvm_calls);free(f.f.v);free(f.f.block);free(f.f.vars);free(f.f.calls);free(f.f.call_args);free(f.f.param_f64);free(f.f.param_restrict);free((void *)f.f.param_stack);
  free(f.f.switches);free(f.f.switch_cases);free(f.inline_local);free(f.values);free(f.blockmap);free(f.args);free(f.param_slot);free(f.param_abi);free(f.shared_air_ids);free(f.shared_map);
  return why;
}
const char *cir_emit_air_llvm_str(char **out,size_t *out_len,const CirModule *m){
  if(!out||!out_len||!m)return "missing AIR LLVM module";
  CLModule x={.m=m};const char *why=cl_prepare(&x);
  char *text=NULL;size_t len=0;FILE *buffer=NULL;
  if(!why&&!(buffer=open_memstream(&text,&len)))why="cannot buffer AIR LLVM module";
  if(!why){
    fputs("; CIR -> AIR -> typed AIR LLVM scalar module\nsource_filename = \"",buffer);
    const char *source=m->llvm_source_name?m->llvm_source_name:"<air>";
    for(const unsigned char *p=(const unsigned char *)source;*p;p++){
      if(*p<32||*p>126||*p=='"'||*p=='\\')fprintf(buffer,"\\%02X",*p);
      else fputc(*p,buffer);
    }
    fputs("\"\ntarget datalayout = \"e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\ntarget triple = \"x86_64-unknown-linux-gnu\"\n\n",buffer);
    if(!x.ntables)why=cir_llvm_globals(buffer,m,NULL,NULL);
  }
  if(!why){
    for(size_t j=0;j<x.nfuncs;j++)if(x.funcs[j].referenced&&!x.funcs[j].def)cl_declare(buffer,x.funcs+j);
    air_emit_llvm_intrinsics(buffer);
    bool va=false;
    for(size_t j=0;!va&&j<m->len;j++)for(size_t b=0;!va&&b<m->fns[j]->len;b++)
      for(size_t k=0;k<m->fns[j]->blocks[b].len;k++){
        CirOp op=m->fns[j]->blocks[b].inst[k].op;
        if(op==CIR_VA_START||op==CIR_VA_COPY||op==CIR_VA_END){va=true;break;}
      }
    if(va)fputs("declare void @llvm.va_start.p0(ptr)\n"
                "declare void @llvm.va_copy.p0(ptr, ptr)\n"
                "declare void @llvm.va_end.p0(ptr)\n",buffer);
    Names names={0};AirCirArena shared;air_cir_init(&shared,AIR_CIR_DIALECT_C23);
    for(size_t j=0;!why&&j<x.nfuncs;j++)if(x.funcs[j].def)why=cl_function(buffer,&x,x.funcs+j,&names,&shared);
    air_cir_free(&shared);free(names.data);free(names.slots);
  }
  /* Blockaddress relocations need actual translate() block mapping. LLVM
   * permits forward global references; keep ordinary module bytes/order. */
  if(!why&&x.ntables)why=cir_llvm_globals(buffer,m,cl_label_resolve,&x);
  /* Externally visible definitions remain preemptible unless source
   * visibility says otherwise, matching Clang's semantic-interposition flag. */
  if(!why)fputs("\n!llvm.module.flags = !{!0}\n"
               "!0 = !{i32 1, !\"SemanticInterposition\", i32 1}\n",buffer);
  if(buffer){
    if(ferror(buffer)&&!why)why="cannot write AIR LLVM module";
    if(fclose(buffer)&&!why)why="cannot finish AIR LLVM module";
  }
  free(x.labels);free(x.tables);free(x.funcs);
  if(why){free(text);return why;}
  *out=text;*out_len=len;return NULL;
}
