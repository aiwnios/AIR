/* Private, read-only two-eightbyte parameters in ordinary SysV leaves.
 * Keep the original argument slots and result ABI. The only other admitted
 * object is a fully initialized constant built in its own return block.
 * Validate the entire use graph before eliding a single address. */
typedef struct {
  CirId root;
  unsigned offset, param, writer, defined;
  uint64_t bits[2];
} PairValue;

typedef struct PairPlan {
  PairValue value[256];
  uint64_t constant[256];
  uint8_t known[256];
  unsigned first_var;
} PairPlan;

static bool pair_type(CirType t){
  return t.kind==CIR_AGG&&t.size==16&&t.align==8&&!t.flags&&
         t.abi==(AIR_ABI_INTEGER|(AIR_ABI_INTEGER<<2));
}

static bool pair_leaf(const CirFn *f,PairPlan *p){
  unsigned params=0;
  uint8_t seen[256]={0};
  for(unsigned b=0;b<f->len;b++){
    const CirBlock *bb=&f->blocks[b];
    unsigned reads=0,comparisons=0;
    for(size_t k=0;k<bb->len;k++){
      const CirInst *i=bb->inst+k;
      CirId id=i->id;
      if(id>=f->next_id||i->a>=f->next_id||i->b>=f->next_id||
         cir_nargs(i)||(i->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK)))return false;
      /* Physical block order need not be dominance order. Never let a
       * forward reference conceal an address use from this one-pass scan. */
      if((i->a&&!seen[i->a])||(i->b&&!seen[i->b])||(id&&seen[id]))return false;
      seen[id]=1;
      PairValue *v=p->value+id,*a=p->value+i->a,*src=p->value+i->b;
      PairValue *obj=p->value+a->root;
      if(src->root&&i->op!=CIR_COPY)return false;
      switch(i->op){
      case CIR_LOCAL:
        if(b||!id||i->imm!=16||i->hi!=8||!(i->subop&CIR_LOCAL_PLAIN_RECORD)||
           (i->subop&CIR_LOCAL_ADDR_TAKEN))return false;
        v->root=id;
        break;
      case CIR_PARAM:
        if(b||!id||i->imm>=f->nparams||!pair_type(i->type)||(params&(1u<<i->imm)))return false;
        params|=1u<<i->imm;
        v->root=id;v->param=(unsigned)i->imm+1;
        break;
      case CIR_COPY:
        if(b||id||!pair_type(i->type)||a->root!=i->a||!a->root||a->param||a->writer||
           src->root!=i->b||!src->param||src->writer)return false;
        a->param=src->param;
        a->writer=1;
        break;
      case CIR_PTRADD:
        if(!id||!a->root||!p->known[i->b]||p->constant[i->b]>=16-a->offset)return false;
        v->root=a->root;v->offset=a->offset+(unsigned)p->constant[i->b];
        break;
      case CIR_LOAD:case CIR_STORE:{
        unsigned n=i->type.size,off=a->offset;
        if(!a->root||!forwarded_type(i->type)||i->type.kind!=CIR_INT||
           (i->type.flags&CIR_BOOL)||i->type.abi||
           (off&7)+n>8)return false;
        if(i->op==CIR_LOAD){
          if(!id||!obj->param||!obj->writer)return false;
          /* Four resident words leave two ordinary caller-saved GPRs
           * for field extraction. Six leave none. Prefer normal frame
           * homes for wider expressions or six-word subfield reads. */
          if(++reads>2||(f->nparams==3&&n<8))return false;
          break;
        }
        if(id||obj->param||!p->known[i->b]||(obj->writer&&obj->writer!=b+1))return false;
        obj->writer=b+1;
        obj->defined|=((1u<<n)-1)<<off;
        unsigned shift=(off&7)*8;
        uint64_t mask=(UINT64_MAX>>(64-8*n))<<shift;
        obj->bits[off/8]=(obj->bits[off/8]&~mask)|((p->constant[i->b]<<shift)&mask);
        break;
      }
      case CIR_RETURN:
        if(!a->root||a->offset||!obj->writer||
           (!obj->param&&(obj->writer!=b+1||obj->defined!=0xffff)))return false;
        break;
      case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:
        if(!id||a->root||++comparisons>1)return false;
        break;
      case CIR_CONST:case CIR_CAST:case CIR_NEG:
        if(!id||a->root||i->type.kind!=CIR_INT||i->type.bits>64)return false;
        if(i->op==CIR_NEG){
          if(!p->known[i->a])return false;
          CirInst neg={.op=CIR_CONST,.type=i->type,.imm=0-p->constant[i->a]};
          p->known[id]=cir_sroa_const_int(&neg,p->constant,p->known,p->constant+id);
        }else p->known[id]=cir_sroa_const_int(i,p->constant,p->known,p->constant+id);
        break;
      case CIR_BRANCH:case CIR_JUMP:
        if(a->root||i->yes==1||(i->op==CIR_BRANCH&&i->no==1))return false;
        break;
      default:return false;
      }
    }
  }
  return params==(1u<<f->nparams)-1;
}

static PairPlan *pair_plan(Fn *s){
  const CirFn *f=s->src;
  if(!pair_type(f->result)||!f->nparams||f->nparams>3||f->len>48||f->next_id>256||
     f->variadic||f->ms_abi||f->preserve_none||f->has_musttail||f->has_alloca||
     f->gnu_setjmp||f->noipa||!f->has_escape_facts)return NULL;
  AbiBank bank={0};
  for(unsigned j=0;j<f->nparams;j++)
    if(!pair_type(f->params[j])||!alloc_regabi(&bank,f->params[j]))return NULL;
  PairPlan *p=calloc(1,sizeof *p);
  if(!p)return NULL;
  if(!pair_leaf(f,p)){free(p);return NULL;}
  /* Additional cross-block scalars compete for the same home bank. */
  for(CirId id=1;id<f->next_id;id++)
    if(!p->value[id].root&&s->values[id].exported){free(p);return NULL;}
  for(CirId id=1;id<f->next_id;id++)if(p->value[id].root)
    s->values[id].exported=s->values[id].fixed_frame=false;
  /* The return address is observable to AIR alias analysis. In particular
   * cir_frame_private would let dead-store elimination drop both words. */
  air_features_set(&s->f.features,AIR_OPT_FEATURE_X64_PAIR_RETURN,1);
  return p;
}

static unsigned pair_word(Fn *s,CirId id,unsigned lane){
  PairPlan *p=s->pair;
  const PairValue *obj=p->value+p->value[id].root;
  if(!obj->param)return rawimm(s,obj->bits[lane]);
  unsigned var=p->first_var+2*(obj->param-1)+lane;
  s->f.vars[var].uses++;
  return put(s,AIR_VGET,AIR_U64,0,0,0,var);
}

static unsigned pair_result(Fn *s,CirId id){
  unsigned lo=pair_word(s,id,0),hi=pair_word(s,id,1);
  /* One shared scratch object is sufficient on mutually exclusive exits.
   * Keep a valid ordinary memory return even if target folding declines. */
  s->f.frame_size=16;
  unsigned dst=put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,(uint64_t)-16);
  unsigned next=put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,(uint64_t)-8);
  put(s,AIR_STORE,AIR_U64,dst,lo,8,0);
  put(s,AIR_STORE,AIR_U64,next,hi,8,0);
  return dst;
}
