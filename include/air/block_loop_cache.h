/* One bounded, typed scalar-memory recurrence per function. All observers
 * retain the original stores unless the bytes are an unescaped, initialized
 * local frame range and every normal exit has an exclusive writeback block.
 * No first-iteration guess, no edge splitting, no speculative external load. */
#pragma once
#include "block_aa.h"

enum { AIR_LC_VALUES=1024, AIR_LC_TRIES=32 };
typedef struct {
  AirOp base;
  unsigned arg, pos;
  uint64_t off;
} AirLcAddr;

typedef struct {
  unsigned seed, load, head, pre, reads, writes, move;
  uint64_t exits;
  AirLcAddr key;
  uint8_t site[AIR_LC_VALUES]; /* 1: replace load; 2: update after store */
} AirLoopCache;

static inline int air_lc_addr(const AirFunction *f,unsigned id,AirLcAddr *out) {
  uint64_t off=0;
  for(unsigned depth=0;depth<8;depth++){
    const AirValue *v=&f->v[id];
    if(air_int_width(v->type)!=64 || v->symbol_kind)return 0;
    switch(v->op){
    case AIR_FRAME_ADDR:case AIR_DATA_ADDR:
      *out=(AirLcAddr){v->op,v->op==AIR_DATA_ADDR?(unsigned)v->aux:0,id,off+v->imm};return 1;
    case AIR_VGET:
      if(v->imm>=f->nvars||v->type!=f->vars[v->imm].type||v->aux)return 0;
      /* fall through */
    case AIR_ARG:
      *out=(AirLcAddr){v->op,(unsigned)v->imm,id,off};return 1;
    case AIR_COPY:id=v->a;break;
    case AIR_ADD:case AIR_SUB:
      if(aa_numeric_imm(&f->v[v->b])&&air_int_width(f->v[v->b].type)==64){
        off+=v->op==AIR_ADD?f->v[v->b].imm:-f->v[v->b].imm;id=v->a;
      }else if(v->op==AIR_ADD&&aa_numeric_imm(&f->v[v->a])&&air_int_width(f->v[v->a].type)==64){
        off+=f->v[v->a].imm;id=v->b;
      }else return 0;
      break;
    default:return 0;
    }
  }
  return 0;
}

static inline int air_lc_same(AirLcAddr x,AirLcAddr y){
  return x.base==y.base&&x.arg==y.arg&&x.off==y.off;
}
/* Explicit allowlist: an unknown op cannot silently become transparent on a
 * later AIR extension. Nontrapping operations allowed ahead of a moved load
 * are a stricter subset (exclude all memory and FP). */
static inline int air_lc_pure(AirOp op) {
  switch(op){
  case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_COPY:
  case AIR_VGET: case AIR_VSET: case AIR_FRAME_ADDR: case AIR_DATA_ADDR:
  case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR:
  case AIR_SAR: case AIR_ICMP: case AIR_SELECT:return 1;
  default:return 0;
  }
}
static inline int air_lc_load(const AirValue *v) {
  unsigned w=(unsigned)v->aux&15;
  return v->op==AIR_LOAD && !v->symbol_kind && (v->type==AIR_U64||v->type==AIR_I64) &&
      (w==1||w==2||w==4||w==8) && !((unsigned)v->aux&~31u);
}
static inline int air_lc_store(const AirFunction *f,const AirValue *v,unsigned w) {
  return v->op==AIR_STORE && (unsigned)v->aux==w && !v->symbol_kind &&
         air_int_width(f->v[v->b].type)==64;
}
static inline int air_lc_disjoint(const AirFunction *f,const AirAaFacts *fa,
                                  unsigned load,unsigned i) {
  AirAaAccess a,b;
  if(!air_aa_access(fa,f,load,&a)||!air_aa_access(fa,f,i,&b))return 0;
  /* Distinct TBAA labels do not establish an invariant address. Require
   * frame/root evidence for other writes even in strict-aliasing builds. */
  a.type_tag=b.type_tag=0;
  /* A shared restrict-root identity is not sufficient here: exact
   * offsets may come from pointer homes whose immutability is not proved
   * by this loop planner. Until that provenance is independently checked,
   * decline same-root offset disjointness. Known frame ranges and different
   * clean restrict roots still use the ordinary byte-range/root proof. */
  if(a.root&&a.root==b.root)a.exact=b.exact=0;
  return air_aa_access_disjoint(&a,&b);
}
static inline int air_lc_match(const AirFunction *f,const AirAaFacts *fa,
                               const AirCfg *cfg,const uint64_t *pred,unsigned h,
                               unsigned read,AirLoopCache *p) {
  unsigned pre=cfg->entry_pred[h], w=(unsigned)f->v[read].aux&15;
  uint64_t members=cfg->members[h], scan=members, exits=0;
  AirLcAddr key;
  if(!air_lc_addr(f,f->v[read].a,&key))return 0;
  *p=(AirLoopCache){.head=h,.pre=pre,.load=read,.seed=UINT_MAX,.key=key};
  int wb=key.base==AIR_FRAME_ADDR && fa->frame_no_escape &&
      (int64_t)key.off>=-(int64_t)f->frame_size && (int64_t)key.off<=-(int64_t)w;
  while(scan){
    unsigned k=air_cfg_take(&scan);
    if(k!=h && (pred[k]&~members))return 0;
    uint64_t succ;
    if(!air_cfg_successors(f,k,&succ))return 0;
    exits|=succ&~members;
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++){
      const AirValue *v=&f->v[i];
      if(v->op==AIR_VSET&&key.base==AIR_VGET&&v->imm==key.arg)return 0;
      if(air_lc_pure(v->op))continue;
      if(!air_is_scalar_memory(v->op)||air_mem_is_volatile(v)||air_mem_has_unknown_mode(v))return 0;
      AirLcAddr a;
      if(air_lc_addr(f,v->a,&a)&&air_lc_same(key,a)){
        if(v->op==AIR_STORE){
          if(!air_lc_store(f,v,w))return 0;
          p->site[i]=2;p->writes++;
        }else if(air_lc_load(v)&&v->aux==f->v[read].aux&&v->type==f->v[read].type){
          p->site[i]=1;p->reads++;
        }else wb=0; /* Different interpretation/size can observe memory. */
      }else if(v->op==AIR_STORE&&!air_lc_disjoint(f,fa,read,i))return 0;
      else if(v->op==AIR_LOAD&&wb&&!air_lc_disjoint(f,fa,read,i))wb=0;
    }
  }
  if(!p->writes)return 0; /* Read-only LICM is not a memory recurrence. */
  const AirBlock *b=&f->block[pre];
  for(unsigned end=b->end;end>b->start;){
    unsigned i=--end;const AirValue *v=&f->v[i];
    if(air_lc_pure(v->op))continue;
    if(!air_is_scalar_memory(v->op)||air_mem_is_volatile(v)||air_mem_has_unknown_mode(v))break;
    AirLcAddr a;
    if(air_lc_addr(f,v->a,&a)&&air_lc_same(key,a)&&
       (air_lc_store(f,v,w)||(air_lc_load(v)&&v->type==f->v[read].type&&v->aux==f->v[read].aux))){
      if(key.base==AIR_VGET)
        for(unsigned j=a.pos+1;j<b->end;j++)
          if(f->v[j].op==AIR_VSET&&f->v[j].imm==key.arg)return 0;
      p->seed=i;break;
    }
    if(v->op==AIR_STORE&&!air_lc_disjoint(f,fa,read,i))break;
  }
  if(p->seed==UINT_MAX){
    /* Header load executes even when its branch exits immediately. Only
     * move it onto a sole-successor entry, after all preheader effects. */
    uint64_t succ;
    if(!air_cfg_successors(f,pre,&succ)||succ!=air_cfg_bit(h)||
       read<f->block[h].start||read>=f->block[h].end)return 0;
    for(unsigned i=f->block[h].start;i<read;i++)
      if(!air_lc_pure(f->v[i].op)||air_is_float_type(f->v[i].type)||f->v[i].type==AIR_SVEC)return 0;
    p->move=1;
  }
  /* A dominating original store proves the private range initialized and
   * writable even on the zero-trip route. Reject mixed-entry exits. */
  if(!wb||!p->writes||p->move||f->v[p->seed].op!=AIR_STORE)exits=0;
  for(uint64_t e=exits;e;){
    unsigned k=air_cfg_take(&e);
    if(!k || (pred[k]&~members)){exits=0;break;}
  }
  /* A fresh home is local to this loop. If the private frame location is
   * also live in another loop, a local rewrite can evict a whole-function
   * register home and introduce a spill/reload on the other backedge.
   * Do not substitute code-size estimates for this ownership check. */
  int64_t frame;
  if(air_aa_frame_offset_ex(fa,f,f->v[read].a,&frame)){
    uint64_t other=0;
    for(uint64_t heads=cfg->headers;heads;)other|=cfg->members[air_cfg_take(&heads)];
    other&=~members;
    while(other){
      const AirBlock *q=&f->block[air_cfg_take(&other)];
      for(unsigned j=q->start;j<q->end;j++){
        AirAaAccess a;
        if(air_aa_access(fa,f,j,&a)&&a.frame.known&&
           air_aa_ranges_overlap(a.frame,(AirFrameRange){frame,w,1}))return 0;
      }
    }
  }
  p->exits=exits;
  return 1;
}

static inline int air_loop_cache_plan(const AirFunction *f,AirLoopCache *p){
  if(!f || f->nb<2||f->nb>AIR_CFG_MAX_BLOCKS||f->nv>AIR_LC_VALUES||
     f->nvars>AIR_LC_VALUES||f->argc>64||f->nasms||f->nswitches||
     f->ncall_args>AIR_LC_VALUES||f->ncalls>AIR_LC_VALUES||
     f->x64_place_raw||!f->block)return 0;
  int back=0;
  for(unsigned k=0;k<f->nb;k++)
    if((f->block[k].exit==AIR_JMP||f->block[k].exit==AIR_JNZ)&&f->block[k].target<=k){back=1;break;}
  if(!back||!air_flow_safe(f))return 0;
  for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_LADDR)return 0;
  AirCfg cfg;uint64_t pred[AIR_CFG_MAX_BLOCKS];
  if(!air_cfg_analyze_predecessors(f,&cfg,pred)||!cfg.headers)return 0;
  AirAaFacts fa={0};
  if(!air_aa_facts_build(f,&fa))return 0;
  /* Stronger than a producer's private-frame hint: require the actual AIR
   * derivations, uses and exit results to pass the no-escape check as well. */
  if(fa.frame_no_escape&&f->cir_frame_private)fa.frame_no_escape=aa_frame_no_escape(f,&fa);
  int ok=0;unsigned tries=AIR_LC_TRIES;
  for(uint64_t headers=cfg.headers&cfg.dedicated_preheaders;headers&&!ok&&tries;){
    unsigned h=air_cfg_take(&headers);
    for(uint64_t scan=cfg.members[h];scan&&!ok&&tries;){
      unsigned k=air_cfg_take(&scan);
      for(unsigned i=f->block[k].start;i<f->block[k].end&&!ok&&tries;i++)
        if(air_lc_load(&f->v[i])){tries--;ok=air_lc_match(f,&fa,&cfg,pred,h,i,p);}
    }
  }
  air_aa_facts_dispose(&fa);return ok;
}

/* Apply only to an owned trial clone. No caller-owned array is touched;
 * descriptor argument spans are remapped once even if multiple calls share
 * them. The original CFG and terminator order never change. */
static inline int air_loop_cache_apply(AirFunction *f,const AirLoopCache *p) {
  const AirValue ld=f->v[p->load]; unsigned w=(unsigned)ld.aux&15, slot=f->nvars;
  unsigned cap=f->nv+2*p->writes+3*__builtin_popcountll(p->exits)+8;
  AirValue *nv=malloc(cap*sizeof *nv);
  if(!nv)return 0;
  AirVar *vars=realloc(f->vars,(slot+1)*sizeof *vars);
  if(!vars){free(nv);return 0;}
  f->vars=vars;f->varcap=f->nvars=slot+1;
  vars[slot]=(AirVar){.type=ld.type};
  unsigned n=0,map[AIR_LC_VALUES];
  for(unsigned k=0;k<f->nb;k++){
    AirBlock *b=&f->block[k];unsigned start=b->start,end=b->end;b->start=n;
    if(p->exits&air_cfg_bit(k)){
      unsigned a=n;nv[n++]=(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=p->key.off};
      nv[n++]=(AirValue){.op=AIR_VGET,.type=ld.type,.imm=slot};vars[slot].uses++;
      nv[n++]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=a,.b=a+1,.aux=(int)w};
    }
    for(unsigned i=start;i<end;i++){
      AirValue v=f->v[i];map[i]=n;
      int ar=air_arity(v.op);
      if(ar>=1||(v.op==AIR_CALL&&!f->calls[v.aux].is_short))v.a=map[v.a];
      if(ar>=2)v.b=map[v.b];
      if(ar==3)v.c=map[v.c];
      if(p->site[i]==1){
        nv[n++]=(AirValue){.op=AIR_VGET,.type=ld.type,.imm=slot,.line=v.line};vars[slot].uses++;
      }else{
        int set=p->site[i]==2||i==p->seed;
        unsigned data=v.op==AIR_STORE?v.b:n;
        if(!p->exits||p->site[i]!=2)nv[n++]=v; /* keep external write-through */
        if(set){
          if(v.op==AIR_STORE&&w!=8){
            nv[n++]=(AirValue){.op=(ld.aux&16)?AIR_SEXT:AIR_ZEXT,.type=ld.type,.a=data,.aux=(int)w};
            data=n-1;
          }
          nv[n++]=(AirValue){.op=AIR_VSET,.type=ld.type,.a=data,.imm=slot,.line=v.line};
          vars[slot].uses++;
        }
      }
    }
    if(p->move&&k==p->pre){
      AirValue base=f->v[p->key.pos];unsigned a=n;
      if(base.op==AIR_FRAME_ADDR||base.op==AIR_DATA_ADDR)base.imm=p->key.off;
      nv[n++]=base;
      if(base.op==AIR_VGET)vars[base.imm].uses++;
      if(base.op!=AIR_FRAME_ADDR&&base.op!=AIR_DATA_ADDR&&p->key.off){
        nv[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=p->key.off};
        nv[n++]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=a,.b=a+1};a=n-1;
      }
      nv[n]=ld;nv[n++].a=a;unsigned val=n-1;
      nv[n++]=(AirValue){.op=AIR_VSET,.type=ld.type,.a=val,.imm=slot,.line=ld.line};
      vars[slot].uses++;
    }
    b->end=n;if(air_exit_has_value(b->exit))b->result=map[b->result];
  }
  for(unsigned j=0;j<f->ncall_args;j++)f->call_args[j].val=map[f->call_args[j].val];
  for(unsigned j=0;j<f->ncalls;j++)if(f->calls[j].has_vargc_val)
    f->calls[j].vargc_val=map[f->calls[j].vargc_val];
  free(f->v);f->v=nv;f->nv=n;f->vcap=cap;
  return air_valid(f);
}
