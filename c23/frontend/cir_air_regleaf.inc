/* One-register SysV aggregates are addresses in CIR but words on the ABI.
 * On a straight-line, address-unobservable leaf, lower a private shadow body
 * using the *same* external argument registers and RAX result. Do not mutate
 * the source signature, other callers, or serialized CIR. No stack ABI,
 * padding reconstruction, structure layout guesses, partial or aliased writes. */
typedef struct { CirFn fn; CirBlock block; CirType params[6]; CirInst *inst; } RegLeafView;
static bool regleaf_size(unsigned n){return n==1||n==2||n==4||n==8;}
static bool regleaf_record(CirType t){
  return t.kind==CIR_AGG&&t.abi==AIR_ABI_INTEGER&&!t.flags&&
         regleaf_size(t.size)&&t.align&&t.align<=8;
}
static bool regleaf_scalar(CirType t){
  return !t.abi&&!(t.flags&~CIR_UNSIGNED)&&regleaf_size(t.size)&&t.bits==8*t.size&&
         (t.kind==CIR_INT||t.kind==CIR_PTR);
}
static CirType regleaf_uint(unsigned n){
  return (CirType){.kind=CIR_INT,.flags=CIR_UNSIGNED,.size=n,.align=n,.bits=n*8};
}
static bool regleaf_view(const CirFn *f,RegLeafView *o){
  enum { IDS=192, OPS=128 };
  if(f->len!=1||!f->blocks[0].len||f->blocks[0].len>OPS||f->next_id>IDS||
     f->nparams>6||f->variadic||f->ms_abi||f->preserve_none||f->has_musttail||f->gnu_setjmp||f->has_alloca||f->noipa)return false;
  bool records=regleaf_record(f->result);
  if(!records&&!regleaf_scalar(f->result))return false;
  for(size_t p=0;p<f->nparams;p++){
    CirType t=f->params[p];
    if(regleaf_record(t)){o->params[p]=regleaf_uint(t.size);records=true;}
    else if(regleaf_scalar(t))o->params[p]=t;
    else return false;
  }
  if(!records)return false;
  typedef struct { CirId root,word; CirType type; uint8_t bytes,param,zero; } Val;
  Val v[IDS+1]={0};
  size_t n=0;unsigned next=f->next_id;
  size_t len=f->blocks[0].len;
  CirInst *body=malloc((len+1)*sizeof *body);if(!body)return false;
  for(size_t k=0;k<len;k++){
    CirInst in=f->blocks[0].inst[k];CirId id=in.id;
    if(id>=f->next_id||in.a>=f->next_id||in.b>=f->next_id||cir_nargs(&in)||
       (in.type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK)))goto fail;
    Val *a=v+v[in.a].root,*b=v+v[in.b].root;
    switch(in.op){
    case CIR_PARAM:{
      if(!id||in.imm>=f->nparams)goto fail;
      if(regleaf_record(in.type)){
        if(f->params[in.imm].abi!=in.type.abi||f->params[in.imm].size!=in.type.size)goto fail;
        v[id]=(Val){.root=id,.word=id,.bytes=in.type.size,.param=1};
        in.type=o->params[in.imm];
      }
      break;
    }
    case CIR_LOCAL:
      if(!id||in.imm>8||!regleaf_size((unsigned)in.imm)||in.hi>8)goto fail;
      v[id]=(Val){.root=id,.bytes=in.imm};continue;
    case CIR_PTRADD:
      if(!a->root||!id||!v[in.b].zero)goto fail;
      v[id].root=a->root;continue;
    case CIR_STORE:
      if(!a->root||a->param||b->root||!in.b||!regleaf_scalar(in.type)||
         in.type.size!=a->bytes||!same_forwarded_type(in.type,v[in.b].type))goto fail;
      a->word=in.b;continue;
    case CIR_COPY:
      if(!a->root||a->param||!b->root||!b->word||!regleaf_record(in.type)||
         a->bytes!=in.type.size||b->bytes!=a->bytes)goto fail;
      a->word=b->word;continue;
    case CIR_LOAD:
      if(!regleaf_scalar(in.type))goto fail;
      if(a->root){
        if(!a->word||a->bytes!=in.type.size)goto fail;
        in.op=CIR_CAST;in.a=a->word;
      }
      break;
    case CIR_RETURN:
      if(k+1!=len)goto fail;
      if(regleaf_record(f->result)){
        if(!a->root||!a->word||a->bytes!=f->result.size)goto fail;
        CirType scalar=regleaf_uint(f->result.size);
        body[n++]=(CirInst){.op=CIR_CAST,.id=next,.a=a->word,.type=scalar,.loc=in.loc};
        in.a=next++;in.type=scalar;
      }else if(a->root)goto fail;
      break;
    case CIR_CONST:case CIR_CAST:case CIR_ADD:case CIR_SUB:case CIR_MUL:
    case CIR_AND:case CIR_OR:case CIR_XOR:case CIR_SHL:case CIR_SHR:
    case CIR_NEG:case CIR_BNOT:case CIR_EQ:case CIR_NE:case CIR_LT:
    case CIR_LE:case CIR_GT:case CIR_GE:
      if(a->root||b->root||(in.type.kind!=CIR_INT&&in.type.kind!=CIR_PTR)||in.type.abi)goto fail;
      break;
    default:goto fail;
    }
    if(id){v[id].type=in.type;v[id].zero=in.op==CIR_CONST&&in.type.kind==CIR_INT&&in.imm==0;}
    body[n++]=in;
  }
  if(!n||body[n-1].op!=CIR_RETURN)goto fail;
  o->fn=*f;o->fn.params=o->params;o->fn.blocks=&o->block;o->fn.next_id=next;
  if(regleaf_record(f->result))o->fn.result=regleaf_uint(f->result.size);
  o->fn.ninline_homes=0;o->fn.inline_homes=NULL;o->fn.has_escape_facts=false;
  o->block=(CirBlock){.inst=body,.len=n,.cap=n};o->inst=body;return true;
fail:
  free(body);return false;
}
