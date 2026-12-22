/* Native SysV HolyC aggregate pilot. Source layout remains the declaration's
 * layout; only a plain, contiguous 16-byte class containing two naturally
 * aligned scalar lanes is admitted. No changes to the old one-word ABI. */
typedef struct {
  const void *record;
  uint8_t abi; /* packed AIR_ABI_* lanes, or 0 for ordinary scalar input */
  uint8_t size;
  uint8_t memory; /* >16: SysV MEMORY class, passed on the stack */
  uint8_t sseup;  /* 16-byte vector object behind the activation guard */
} HolyAggregate;
typedef struct {
  HolyAggregate arg[HOLY_AGG_PARAMS], result;
  uint8_t slot[HOLY_AGG_PARAMS], f64[HOLY_AGG_SLOTS], count;
  uint16_t stack_mask; /* by-value memory, indexed by logical parameter */
  bool active;
} HolyAggregateSig;

static const AirStackArg holy_aggregate_stack_arg={.size=16,.align=8};

typedef struct { unsigned integers, sse; } HolyAggregateBank;

static bool holy_aggregate_env(void) {
#if AIWN_ARCH_X86_64 && defined(__linux__) && !AIWN_WIN64 && !AIWN_BLOCK_WASM
  const char *enabled=getenv("AIWN_HOLYC_SYSV_AGGREGATES");
  return enabled && !strcmp(enabled,"1");
#else
  return false;
#endif
}

/* SSEUP activation guard.  HolyC has no vector type today, so this is inert.
 * When the frontend grows one, define AIWN_HOLYC_VECTOR_TYPES together with
 * the CHashClass flag AIWN_HOLYC_VECTOR_TYPE_FLAG; a 16-byte single-member
 * vector is then classified as one SSEUP object instead of two scalar lanes.
 * The signature path rejects it explicitly until the XMM128 home/call
 * lowering is implemented. */
#ifndef AIWN_HOLYC_VECTOR_TYPES
#define AIWN_HOLYC_VECTOR_TYPES 0
#endif
#ifndef AIWN_HOLYC_VECTOR_TYPE_FLAG
#define AIWN_HOLYC_VECTOR_TYPE_FLAG 0
#endif
static int holy_aggregate_sseup(const HcCHashClass *c) {
#if AIWN_HOLYC_VECTOR_TYPES
  if (c && c->size == 16 && c->member_cnt == 1 && c->member_lst_and_root &&
      (c->base.base.flags & AIWN_HOLYC_VECTOR_TYPE_FLAG))
    return 1;
#else
  (void)c;
#endif
  return 0;
}

static int holy_aggregate_raw(const HcCHashClass *c) {
  if (!c) return RT_UNDEF;
  if (c->ptr_stars_cnt) return RT_PTR;
  /* Scalar wrappers in the loaded compiler have explicit forward types. */
  for (unsigned i=0;c->fwd_class && i<16;++i) c=c->fwd_class;
  return (int)c->raw_type;
}

static unsigned holy_aggregate_classify(AirReflectField field[2]) {
  AirReflectType record={.kind=AIR_REFLECT_STRUCT,.storage=AIR_STORAGE_AGGREGATE,
      .bits=128,.size=16,.align=8,.natural_align=8,.fields=field,.nfields=2};
  AirReflectAbi abi;
  if (!air_reflect_type_valid(&record) || !air_reflect_abi_words(&record,&abi) ||
      (abi.word[0]!=AIR_ABI_INTEGER && abi.word[0]!=AIR_ABI_SSE) ||
      (abi.word[1]!=AIR_ABI_INTEGER && abi.word[1]!=AIR_ABI_SSE)) return 0;
  return abi.word[0] | (abi.word[1]<<2);
}

static bool holy_aggregate_field(AirReflectField *field,const char *name,int raw,
                                 int64_t size,unsigned off) {
  if (!name || size!=8 || (raw!=RT_I64i && raw!=RT_U64i && raw!=RT_F64 && raw!=RT_PTR))
    return false;
  AirReflectKind kind=raw==RT_F64 ? AIR_REFLECT_FLOAT :
                      raw==RT_PTR ? AIR_REFLECT_POINTER : AIR_REFLECT_INTEGER;
  *field=(AirReflectField){.name=name,.offset=off,.type={.kind=kind,
      .storage=raw==RT_F64 ? AIR_STORAGE_FLOAT : raw==RT_PTR ? AIR_STORAGE_POINTER :
                            raw==RT_I64i ? AIR_STORAGE_SIGNED_INTEGER : AIR_STORAGE_UNSIGNED_INTEGER,
      .bits=64,.size=8,.align=8,.natural_align=8}};
  return true;
}

static HolyAggregate holy_aggregate_type(const void *p,bool holy) {
  HolyAggregate a={0};
  AirReflectField fields[2];
  if (!p) return a;
  if (holy) {
    const HcCHashClass *c=p;
    if (!(c->base.base.type & HC_HTT_CLASS) || c->ptr_stars_cnt || c->size<=8) return a;
    if (holy_aggregate_sseup(c)) return (HolyAggregate){.record=p,.size=16,.sseup=1};
    a=(HolyAggregate){.record=p,.size=(uint8_t)c->size};
    if (c->size>16) {
      if (c->size>32) return a;
      a.memory=1;
      return a;
    }
    if (c->size!=16 || c->member_cnt!=2 || c->base_class || c->fwd_class) return a;
    const HcCMemberLst *m=c->member_lst_and_root;
    for (unsigned i=0;i<2;++i) {
      if (!m || m->offset!=8*(int)i || m->dim.next || m->dim.total_cnt!=1 ||
          m->flags || m->fun_ptr || !m->member_class) return a;
      const HcCHashClass *f=m->member_class;
      const int raw=f->ptr_stars_cnt ? RT_PTR : holy_aggregate_raw(f);
      if (raw==RT_PTR && !f->ptr_stars_cnt) return a;
      if (!holy_aggregate_field(fields+i,(const char*)m->str,raw,f->size,i*8)) return a;
      m=m->next;
    }
    if (m) return a;
  } else {
    const CHashClass *c=p;
    if (!(c->base.type & HTT_CLASS) || c->ptr_star_cnt || c->sz<=8) return a;
    a=(HolyAggregate){.record=p,.size=(uint8_t)c->sz};
    if (c->sz>16) {
      if (c->sz>32) return a;
      a.memory=1;
      return a;
    }
    if (c->sz!=16 || c->member_cnt!=2 || c->base_class || c->fwd_class) return a;
    const CMemberLst *m=c->members_lst;
    for (unsigned i=0;i<2;++i) {
      if (!m || m->off!=8*(int)i || m->dim.next || m->dim.total_cnt!=1 ||
          m->flags || m->fun_ptr || !m->member_class) return a;
      const CHashClass *f=m->member_class;
      int raw=f->ptr_star_cnt ? RT_PTR : (int)f->raw_type;
      if (raw==RT_PTR && !f->ptr_star_cnt) return a;
      if (!holy_aggregate_field(fields+i,m->str,raw,f->sz,i*8)) return a;
      m=m->next;
    }
    if (m) return a;
  }
  a.abi=(uint8_t)holy_aggregate_classify(fields);
  return a;
}

static bool holy_aggregate_bank(HolyAggregateBank *bank,unsigned first,unsigned second) {
  unsigned gpr=(first==AIR_ABI_INTEGER)+(second==AIR_ABI_INTEGER);
  unsigned fpr=(first==AIR_ABI_SSE)+(second==AIR_ABI_SSE);
  if (bank->integers+gpr>6 || bank->sse+fpr>8) return false;
  bank->integers+=gpr;
  bank->sse+=fpr;
  return true;
}

/* Use declaration identity, not a byte-width guess or an erased pointer.
 * Ordinary signatures return 0; a bad aggregate edge returns -1. */
static int holy_aggregate_signature(const void *fun,bool holy,unsigned count,
                                    HolyAggregateSig *out) {
  if (!fun) return 0;
  const HcCHashFun *hf=holy ? fun : NULL;
  const CHashFun *cf=holy ? NULL : fun;
  const HcCMemberLst *hm=hf ? hf->base.member_lst_and_root : NULL;
  const CMemberLst *cm=cf ? cf->base.members_lst : NULL;
  const void *res=hf ? (const void*)hf->return_class : (const void*)cf->return_class;
  out->result=holy_aggregate_type(res,holy);
  if (out->result.sseup) return -1; /* activation point: XMM128 lowering pending */
  bool found=out->result.size!=0, bad=found && !out->result.abi && !out->result.memory;
  /* MEMORY-class result: slot 0 is the caller-provided hidden sret pointer. */
  if (out->result.memory) out->count=1;
  int param_raw[HOLY_AGG_PARAMS]={0};
  unsigned i=0;
  for (;i<count && (hm || cm);++i) {
    const void *cls=hm ? (const void*)hm->member_class : (const void*)cm->member_class;
    HolyAggregate arg=holy_aggregate_type(cls,holy);
    if (arg.sseup) return -1; /* activation point: XMM128 lowering pending */
    if (arg.size) {
      found=true;
      if ((!arg.abi && !arg.memory) ||
          (hm ? hm->dim.next!=NULL || hm->flags : cm->dim.next!=NULL || cm->flags)) bad=true;
    }
    if (i<HOLY_AGG_PARAMS) {
      out->arg[i]=arg;
      if (cls)
        param_raw[i]=hm ? holy_aggregate_raw(hm->member_class) : (int)cm->member_class->raw_type;
    }
    if (hm) hm=hm->next;
    else cm=cm->next;
  }
  if (!found) return 0;
  if (bad || i!=count || count>HOLY_AGG_SLOTS ||
      (hf ? (hf->base.flags & 0x7f00u) || hf->base.ptr_stars_cnt || hf->arg_cnt!=count :
            (cf->base.flags&(CLSF_VARGS|CLSF_CIMPORT|CLSF_CIMPORT_NAKED|CLSF_FUNPTR)) ||
            cf->base.ptr_star_cnt || cf->argc!=(int64_t)count)) return -1;
  HolyAggregateBank bank={0};
  for (i=0;i<count;++i) {
    out->slot[i]=out->count;
    if (out->arg[i].memory) {
      out->stack_mask|=(uint16_t)(1u<<i);
      out->count+=(uint8_t)((out->arg[i].size+7u)/8u);
      continue;
    }
    if (out->arg[i].abi) {
      unsigned a=out->arg[i].abi&3, b=out->arg[i].abi>>2;
      /* SysV commits both lanes or neither. An exhausted bank passes the
       * whole object in memory and leaves the other bank and any remaining
       * registers available for the next argument. */
      if (!holy_aggregate_bank(&bank,a,b)) {
        out->stack_mask |= (uint16_t)(1u<<i);
        out->count++;
        continue;
      }
      out->f64[out->count++]=(a==AIR_ABI_SSE);
      out->f64[out->count++]=(b==AIR_ABI_SSE);
    } else {
      if (param_raw[i]==RT_F32 || raw_posit(param_raw[i])) return -1;
      bool f64=param_raw[i]==RT_F64;
      (void)holy_aggregate_bank(&bank,f64 ? AIR_ABI_SSE : AIR_ABI_INTEGER,0);
      out->f64[out->count++]=f64;
    }
  }
  out->active=true;
  return 1;
}

static const void *holy_aggregate_node_class(CCmpCtrl *cc,const CLIrArray *ir,
                                             AirVal value) {
  if (!value.origin || value.origin>=(uint32_t)ir->n_order) return NULL;
  const CLFlatNode *nd=CL_IrNode(ir,value.origin);
  if (nd->misc4) return NULL; /* arrays and generic address views are not objects */
  bool borrowed=CIR_IsBorrowed(cc->code_ctrl->ir);
  if (borrowed && !(nd->flags & ICF_HC_BY_VAL)) return NULL;
  return holy_aggregate_type(nd->misc2,borrowed).record;
}

/* Infer the SysV lane plan from the argument objects themselves when an AOT
 * import carries no CHashFun parameter list.  Only scalar/register-class
 * aggregates are inferred; memory-class records still need the declared
 * shape.  Result lanes are left to the ordinary scalar return path. */
static bool holy_aggregate_infer_args(CCmpCtrl *cc,const CLIrArray *ir,AirVal *pv,
                                      int nargs,const void *result_class,
                                      HolyAggregateSig *out) {
  memset(out,0,sizeof *out);
  HolyAggregateBank bank={0};
  bool borrowed=CIR_IsBorrowed(cc->code_ctrl->ir);
  if (result_class) {
    out->result=holy_aggregate_type(result_class,borrowed);
    if (out->result.size && !out->result.abi && !out->result.memory) return false;
    if (out->result.memory) out->count=1;
  }
  for (int i=0;i<nargs;i++) {
    out->slot[i]=out->count;
    const void *rec=pv[i].raw==RT_PTR ? holy_aggregate_node_class(cc,ir,pv[i]) : NULL;
    HolyAggregate a=rec ? holy_aggregate_type(rec,borrowed) : (HolyAggregate){0};
    if (a.size) {
      if (a.memory) {
        out->arg[i]=a;
        out->stack_mask|=(uint16_t)(1u<<i);
        out->count+=(uint8_t)((a.size+7u)/8u);
        continue;
      }
      if (!a.abi) return false;
      unsigned lo=a.abi&3,hi=a.abi>>2;
      if (!holy_aggregate_bank(&bank,lo,hi)) {
        out->stack_mask|=(uint16_t)(1u<<i);
        out->count++;
        continue;
      }
      out->arg[i]=a;
      out->f64[out->count++]=(lo==AIR_ABI_SSE);
      out->f64[out->count++]=(hi==AIR_ABI_SSE);
    } else {
      bool f64=pv[i].raw==RT_F64;
      (void)holy_aggregate_bank(&bank,f64 ? AIR_ABI_SSE : AIR_ABI_INTEGER,0);
      out->f64[out->count++]=f64;
    }
  }
  out->active=true;
  return true;
}

static unsigned holy_aggregate_offset8(AirLower *al,unsigned base) {
  return air_emit(al,AIR_ADD,AIR_I64,base,air_imm(al,8,AIR_I64),0,0,0);
}

typedef struct {
  int64_t off;
  unsigned seen, src, loads[2], stores[2];
} HolyAggregateStackHome;

static void holy_aggregate_copy_record(AirLower *al,unsigned dst,unsigned src,
                                       HolyAggregateStackHome *home) {
  unsigned lo=air_load_mem(al,src,RT_U64i);
  unsigned hi=air_load_mem(al,holy_aggregate_offset8(al,src),RT_U64i);
  air_store_mem(al,dst,RT_U64i,lo,0);
  unsigned store_lo=al->f.nv-1;
  air_store_mem(al,holy_aggregate_offset8(al,dst),RT_U64i,hi,0);
  if (home) {
    home->src=src;
    home->loads[0]=lo; home->loads[1]=hi;
    home->stores[0]=store_lo; home->stores[1]=al->f.nv-1;
  }
}

static void holy_aggregate_copy(AirLower *al,unsigned dst,unsigned src) {
  holy_aggregate_copy_record(al,dst,src,NULL);
}

static void holy_aggregate_copy_n(AirLower *al,unsigned dst,unsigned src,unsigned size) {
  unsigned at=0;
  for (unsigned k=0;k+8<=size;k+=8) {
    unsigned word=air_load_mem(al,k ? air_emit(al,AIR_ADD,AIR_I64,src,
                                               air_imm(al,(int64_t)k,AIR_I64),0,0,0) : src,
                               RT_U64i);
    air_store_mem(al,k ? air_emit(al,AIR_ADD,AIR_I64,dst,
                                 air_imm(al,(int64_t)k,AIR_I64),0,0,0) : dst,
                  RT_U64i,word,0);
    at=k+8;
  }
  if (at<size) {
    unsigned byte=air_load_mem(al,air_emit(al,AIR_ADD,AIR_I64,src,
                                           air_imm(al,(int64_t)at,AIR_I64),0,0,0),
                               RT_U8i);
    air_store_mem(al,air_emit(al,AIR_ADD,AIR_I64,dst,
                             air_imm(al,(int64_t)at,AIR_I64),0,0,0),
                  RT_U8i,byte,0);
  }
}

static void holy_aggregate_home(AirLower *al,const HolyAggregateSig *s,unsigned i,
                                int64_t off,HolyAggregateStackHome *home) {
  unsigned dst=air_emit(al,AIR_FRAME_ADDR,AIR_I64,0,0,0,0,(uint64_t)off);
  if (s->stack_mask&(1u<<i)) {
    /* A shared AIR memory argument yields its incoming stack address. */
    unsigned src=air_emit(al,AIR_ARG,AIR_U64,0,0,0,0,s->slot[i]);
    if (s->arg[i].memory) {
      /* MEMORY-class aggregates arrive as one AIR address argument. */
      holy_aggregate_copy_n(al,dst,src,s->arg[i].size);
      return;
    }
    if (++home->seen==1) {
      home->off=off;
      holy_aggregate_copy_record(al,dst,src,home);
    } else {
      holy_aggregate_copy(al,dst,src);
    }
    return;
  }
  for (unsigned k=0;k<2;++k) {
    unsigned slot=s->slot[i]+k;
    bool sse=s->f64[slot];
    unsigned val=air_emit(al,AIR_ARG,sse?AIR_F64:AIR_I64,0,0,0,0,slot);
    air_store_mem(al,k?holy_aggregate_offset8(al,dst):dst,sse?RT_F64:RT_U64i,val,sse);
  }
}

/* A single immutable stack record in a proved leaf does not need its
 * private frame copy. Keep the two original incoming snapshot reads (so
 * no memory read is moved), and replace only exact field reads in the
 * entry block. Unreferenced, nonvolatile ingress reads can be dropped
 * explicitly: the SysV by-value stack input is a valid 16-byte object. */
enum { AGG_HOME_VALUES=256 };
typedef enum { AGG_VALUE, AGG_FRAME, AGG_INCOMING, AGG_SNAPSHOT, AGG_COPY_STORE } AggHomeRole;
typedef struct { int32_t off; AggHomeRole role; } AggHomeValue;

/* The preceding leaf proof also proves that no frame address escaped.
 * A scalar entry store into a private byte range with no overlapping read
 * is therefore unnecessary. Only the original prologue and exact ARG
 * operands qualify; aggregate operands, body stores and unproved frames
 * retain their existing handling. */
static bool holy_aggregate_dead_scalar_home(const AirFunction *f,
    const AggHomeValue *address,unsigned store) {
  const AirValue *v=&f->v[store];
  if (v->op!=AIR_STORE || address[v->a].role!=AGG_FRAME ||
      address[store].role!=AGG_VALUE || f->v[v->b].op!=AIR_ARG ||
      f->param_stack[f->v[v->b].imm].size || (v->aux&~63u))
    return false;
  unsigned width=v->aux&15u;
  int64_t lo=address[v->a].off, hi=lo+width;
  for (unsigned i=0;i<f->nv;++i) {
    const AirValue *u=&f->v[i];
    int n=air_arity(u->op);
    if ((n>=1 && u->a==store) || (n>=2 && u->b==store) ||
        (n==3 && u->c==store)) return false;
    if (u->op!=AIR_LOAD || address[u->a].role!=AGG_FRAME) continue;
    int64_t from=address[u->a].off, to=from+(u->aux&15u);
    if (from<hi && to>lo) return false;
  }
  for (unsigned i=0;i<f->nb;++i)
    if (air_exit_has_value(f->block[i].exit) && f->block[i].result==store)
      return false;
  return true;
}

static int holy_aggregate_elide_home(AirLower *al,const HolyAggregateStackHome *h,
                                     unsigned prologue_end,unsigned *scalar_homes) {
  AirFunction *f=&al->f;
  if (h->seen!=1 || !f->nb || f->nb>16 || f->nv>AGG_HOME_VALUES ||
      f->is_aot || !f->param_stack || f->is_vararg || f->sysv_ret_abi ||
      f->has_setjmp || f->bc_fail_fn || f->ncalls || f->nasms || f->npins ||
      f->nswitches || al->ndata || f->frame_size<0 ||
      h->off<-(int64_t)f->frame_size || h->off>-16 || (h->off&7) ||
      !air_valid(f))
    return -1;
  const unsigned end=f->block[0].end;
  if (h->src>=end || h->loads[0]>=h->loads[1] ||
      h->loads[1]>=h->stores[0] || h->stores[0]>=h->stores[1] ||
      h->stores[1]>=end)
    return -1;
  const AirValue *src=&f->v[h->src];
  if (src->op!=AIR_ARG || src->type!=AIR_U64 ||
      f->param_stack[src->imm].size!=16 || f->param_stack[src->imm].align!=8)
    return -1;

  AggHomeValue address[AGG_HOME_VALUES]={0};
  int8_t lane[AGG_HOME_VALUES];
  memset(lane,-1,f->nv);
  unsigned loads=0,stores=0,reads=0,used=0;
  address[h->src].role=AGG_INCOMING;
  for (unsigned i=0;i<f->nv;++i) {
    const AirValue *v=&f->v[i];
    if (i==h->src) continue;
    if (v->op==AIR_FRAME_ADDR) {
      int64_t off=(int64_t)v->imm;
      if (v->aux || off<INT32_MIN || off>INT32_MAX-16) return -1;
      address[i]=(AggHomeValue){(int32_t)off,AGG_FRAME};
      continue;
    }
    if (v->op==AIR_ADD) {
      unsigned p=v->a,d=v->b;
      if (address[d].role!=AGG_VALUE) { p=v->b; d=v->a; }
      if (address[p].role==AGG_FRAME || address[p].role==AGG_INCOMING) {
        const AirValue *imm=&f->v[d];
        int64_t extra=(int64_t)imm->imm;
        if (air_int_width(v->type)!=64 || imm->op!=AIR_IMM ||
            air_int_width(imm->type)!=64 || extra<INT32_MIN || extra>INT32_MAX)
          return -1;
        int64_t off=(int64_t)address[p].off+extra;
        if (off<INT32_MIN || off>INT32_MAX-16) return -1;
        address[i]=(AggHomeValue){(int32_t)off,address[p].role};
        continue;
      }
    }
    if (v->op==AIR_LOAD || v->op==AIR_STORE) {
      AggHomeValue at=address[v->a];
      unsigned width=v->aux&15u;
      if ((v->aux&~63u) || (width!=1 && width!=2 && width!=4 && width!=8))
        return -1;
      if (at.role==AGG_INCOMING) {
        unsigned word=at.off==8 ? 1 : 0;
        if (at.off!=8*(int)word || i!=h->loads[word] ||
            v->op!=AIR_LOAD || v->type!=AIR_I64 || (v->aux&~16)!=8)
          return -1;
        loads|=1u<<word;
        address[i].role=AGG_SNAPSHOT;
      } else if (at.role==AGG_FRAME) {
        int64_t rel=(int64_t)at.off-h->off;
        if (rel<16 && rel+width>0) {
          unsigned word=rel==8 ? 1 : 0;
          unsigned expected=v->type==AIR_F64 ? (8|32) : 8;
          if (rel!=8*(int)word || (v->aux&~16)!=expected ||
              (v->type!=AIR_I64 && v->type!=AIR_U64 && v->type!=AIR_F64))
            return -1;
          if (v->op==AIR_STORE) {
            if (i!=h->stores[word] || v->b!=h->loads[word] ||
                address[v->b].role!=AGG_SNAPSHOT || v->type!=AIR_I64)
              return -1;
            stores|=1u<<word;
            address[i].role=AGG_COPY_STORE;
          } else {
            if (i>=end || i<=h->stores[1]) return -1;
            lane[i]=(int8_t)word;
            used|=1u<<word;
            ++reads;
          }
        } else if (v->op==AIR_STORE && address[v->b].role!=AGG_VALUE) {
          return -1;
        }
      } else return -1; /* Unknown memory might alias the private copy. */
      continue;
    }
    /* Reject every possible frame escape (even from another local), opaque
     * memory observer, non-scalar effect, and machine register/frame access. */
    if (v->op==AIR_PIN_ADDR || v->op==AIR_MEMCMP_SMALL ||
        (v->op!=AIR_VSET && air_has_side_effect(v->op)))
      return -1;
    const unsigned args[]={v->a,v->b,v->c};
    int n=air_arity(v->op);
    if (n<0 || n>3) return -1;
    for (int j=0;j<n;++j)
      if (address[args[j]].role!=AGG_VALUE) return -1;
  }
  if (loads!=3 || stores!=3) return -1;
  for (unsigned b=0;b<f->nb;++b) {
    const AirBlock *blk=&f->block[b];
    if ((blk->exit==AIR_JMP || blk->exit==AIR_JNZ) && blk->target<=b) return -1;
    if (blk->exit==AIR_RET || blk->exit==AIR_JNZ) {
      if (address[blk->result].role!=AGG_VALUE) return -1;
    } else if (blk->exit!=AIR_NEXT && blk->exit!=AIR_JMP) return -1;
  }
  /* Commit only after the whole bounded alias/use proof. Keep instruction
   * numbers and source rows. The new references are earlier in block zero. */
  if (prologue_end<=end) {
    for (unsigned i=f->block[0].start;i<prologue_end;++i)
      if (holy_aggregate_dead_scalar_home(f,address,i)) {
        f->v[i].op=AIR_NOP;
        ++*scalar_homes;
      }
  }
  for (unsigned i=0;i<end;++i) {
    AirValue *v=&f->v[i];
    if (lane[i]>=0) {
      v->op=v->type==AIR_F64 ? AIR_BITCAST_I2F : AIR_COPY;
      v->a=h->loads[(unsigned)lane[i]];
      v->b=v->c=0;
      v->aux=v->imm=0;
    }
  }
  for (unsigned word=0;word<2;++word) {
    f->v[h->stores[word]].op=AIR_NOP;
    if (!(used&(1u<<word))) f->v[h->loads[word]].op=AIR_NOP;
  }
  return (int)reads;
}
