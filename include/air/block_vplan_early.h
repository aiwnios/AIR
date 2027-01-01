/* Bounded scalar normalization before counted-loop planning. Only exact
   word-valued constants and proven unique-predecessor facts; no memory
   forwarding, global SSA, scheduling or speculative evaluation. */
#pragma once
#include "block_vectorize_counted.h"

typedef struct {
  unsigned constants, branches, blocks_removed;
} AirVpEarlyStats;

static int air_vpe_literal(const AirValue *v, uint64_t *x) {
  if(v->op!=AIR_IMM || v->symbol_kind || v->aux || air_int_width(v->type)!=64) return 0;
  *x=v->imm;
  return 1;
}

static unsigned air_vpe_constants(AirFunction *f) {
  unsigned count=0;
  for(unsigned k=0;k<f->nb;k++){
    unsigned last[64];for(unsigned z=0;z<64;z++)last[z]=UINT_MAX;
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++) {
      AirValue *v=&f->v[i];
      if(v->op==AIR_CALL||v->op==AIR_RAW_ASM||v->op==AIR_PIN_SET||
         v->op==AIR_PIN_ADDR)for(unsigned z=0;z<64;z++)last[z]=UINT_MAX;
      if(v->op==AIR_VSET&&v->imm<64){
        unsigned slot=(unsigned)v->imm;uint64_t c;
        last[slot]=UINT_MAX;
        if(!v->aux&&f->v[v->a].type==f->vars[slot].type&&
           air_vpe_literal(&f->v[v->a],&c))last[slot]=v->a;
      }else if(v->op==AIR_VGET&&v->imm<64){
        unsigned id=last[v->imm];
        if(id!=UINT_MAX&&f->v[id].type==v->type){
          v->op=AIR_IMM;v->a=v->b=v->c=0;v->aux=0;v->flags=0;v->imm=f->v[id].imm;
          count++;
        }
      }
    unsigned ar=air_mode_arity(v->op, v->aux);
    if(!ar || ar>2 || (air_int_width(v->type)!=64 &&
       !(v->type==AIR_BOOL&&(v->op==AIR_ICMP||v->op==AIR_ZERO)))) continue;
    uint64_t a,b=0,r=0;
    if(!air_vpe_literal(&f->v[v->a],&a) ||
       (ar==2&&!air_vpe_literal(&f->v[v->b],&b))) continue;
    switch(v->op) {
    case AIR_COPY:case AIR_ZEXT:case AIR_SEXT:case AIR_ZERO:
      if(!air_eval_un(v->op,v->aux,a,&r))continue;
      break;
    case AIR_ADD:case AIR_SUB:case AIR_MUL:case AIR_AND:case AIR_OR:case AIR_XOR:
    case AIR_SHL:case AIR_SHR:case AIR_SAR:
      if(!air_eval_bin_width(v->op,64u,a,b,1,&r))continue;
      break;
    case AIR_UDIV:
      /* No signed-overflow/zero-divisor cases. C23 word lowering carries
         exact unsigned values even when a positive literal is I64. */
      if(v->type!=AIR_U64||!b)continue;
      r=a/b;break;
    case AIR_ICMP:
      if(v->aux<0||v->aux>AIR_CC_UGE)continue;
      r=air_eval_icmp_width((AirCc)v->aux,64u,a,b);break;
    default:continue;
    }
    v->op=AIR_IMM;v->a=v->b=v->c=0;v->aux=0;v->flags=0;v->imm=r;
    count++;
    }
  }
  return count;
}

static int air_vpe_test(const AirFunction *f, const AirBlock *b, AirEdgeTest *t) {
  unsigned rel;int inv;
  AirBlock q=*b;
  if(air_cv_relation(f,b->result,&rel,&inv)) {
    q.result=rel;
    if(!air_edge_test(f,&q,t))return 0;
    if(inv)t->mask^=7u;
    return 1;
  }
  return air_edge_test(f,b,t);
}

/* Follow one private virtual slot backwards from its read, through exact
   same-type slot copies or literal writes. Each interblock step needs a
   unique predecessor, and an observed comparison on its actual edge. */
static int air_vpe_prove(const AirFunction *f,const AirVpCfg *cfg,unsigned k,
                         const AirEdgeTest *query,int *taken) {
  unsigned pos=query->id,slot=(unsigned)f->v[pos].imm;
  AirType type=f->v[pos].type;
  for(unsigned depth=0;depth<8;depth++) {
    const AirBlock *b=&f->block[k];
    while(pos>b->start) {
      const AirValue *v=&f->v[--pos];
      if(v->op==AIR_CALL||v->op==AIR_RAW_ASM||v->op==AIR_PIN_SET||
         v->op==AIR_PIN_ADDR||v->op==AIR_WASM_TRY||v->op==AIR_WASM_LONGJMP)return 0;
      if(v->op!=AIR_VSET||v->imm!=slot)continue;
      const AirValue *src=&f->v[v->a];
      uint64_t c;
      if(src->type!=type)return 0;
      if(air_vpe_literal(src,&c)) {
        AirEdgeTest fact={0,2u,0,c,query->width};
        unsigned outcomes=air_edge_outcomes(&fact,query);
        unsigned hits=outcomes&query->mask;
        if(!outcomes||(hits&&hits!=outcomes))return 0;
        *taken=hits!=0;return 1;
      }
      if(src->op!=AIR_VGET||v->a<b->start||v->a>=pos)return 0;
      slot=(unsigned)src->imm;pos=v->a;
    }
    unsigned p[2];
    if(k==0||air_vp_cfg_preds(cfg,k,p,2)!=1||p[0]==k)return 0;
    const AirBlock *pred=&f->block[p[0]];
    AirEdgeTest fact;
    if(pred->exit==AIR_JNZ&&pred->target!=air_jnz_false(pred,p[0])&&
       air_vpe_test(f,pred,&fact)&&f->v[fact.id].op==AIR_VGET&&
       f->v[fact.id].imm==slot&&f->v[fact.id].type==type&&
       air_edge_slot_unchanged(f,fact.id+1,pred->end,slot)) {
      if(pred->target!=k)fact.mask^=7u;
      unsigned outcomes=air_edge_outcomes(&fact,query),hits=outcomes&query->mask;
      if(outcomes&&(!hits||hits==outcomes)){*taken=hits!=0;return 1;}
    }
    k=p[0];pos=pred->end;
  }
  return 0;
}

/* Source producer owns its AIR arrays. Keep all value/slot IDs during
   proof; branch rewrites remove edges only. Afterwards the existing safe
   CFG cleanup can compact dead blocks and single-predecessor chains. */
static AirVpEarlyStats air_vp_early_canonicalize_policy(AirFunction *f, int source_edges_proven) {
  AirVpEarlyStats st={0};
  /* Current source inlining can leave 65–128 blocks after explicit UB edges
     have already been proved and bypassed. Admit that bounded cleanup only
     when those source-owned proofs exist; ordinary opt-in remains 64. */
  unsigned cap=source_edges_proven?128u:64u;
  if(!f||!f->loop_vectorize||f->nb<4||f->nb>cap||f->nv>4096||
     f->nasms||f->npins||f->nswitches||f->bc_fail_fn||f->is_vararg||
     f->has_setjmp||f->x64_gnu_setjmp||f->x64_debug||f->x64_cfi||
     f->block_counts||f->branch_prob||f->cir_hazard_certs||f->ncir_hazard_certs||
     f->e2k_blocks||(!f->skip_verify&&!air_valid(f))||(f->x64_opt_flags&AIR_X64_OPT_NO_CFG_CLEANUP))return st;
  for(unsigned i=0;i<f->nv;i++) switch(f->v[i].op){
    case AIR_LADDR:case AIR_WASM_TRY:case AIR_WASM_LONGJMP:case AIR_WASM_AOT_YIELD:
    case AIR_RAW_ASM:case AIR_PIN_ADDR:case AIR_PIN_SET:return st;
    default:break;
  }
  for(unsigned k=0;k<f->nb;k++)if(f->block[k].exit==AIR_JMPI)return st;
  st.constants=air_vpe_constants(f);
  /* Recompute exact predecessor sets after each edge-removal round. */
  for(unsigned round=0;round<3;round++){
    AirVpCfg cfg;
    if(!air_vp_cfg_build(f,&cfg))break;
    unsigned changed=0;
    for(unsigned k=0;k<f->nb;k++){
      AirBlock *b=&f->block[k];
      if(b->exit!=AIR_JNZ)continue;
      int taken=0;uint64_t c;
      const AirValue *v=&f->v[b->result];
      AirEdgeTest q;
      if(v->op==AIR_IMM&&!v->symbol_kind&&!air_is_float_type(v->type))taken=v->imm!=0;
      else if(!air_vpe_test(f,b,&q)||!air_vpe_prove(f,&cfg,k,&q,&taken))continue;
      b->target=taken?b->target:air_jnz_false(b,k);b->exit=AIR_JMP;b->result=0;
      air_block_clear_jnz_false(b);
      changed++;
    }
    air_vp_cfg_dispose(&cfg);
    st.branches+=changed;
    if(!changed)break;
  }
  /* Rebuilding block/value indexes is the existing CFG pass's job, and
     only when branch proofs created dead edges. Source owner has mutable
     call tables; no labels, debug, PGO, hazard or switch metadata admitted. */
  if(st.branches || source_edges_proven) {
    unsigned before=f->nb;
    AirAllocation a={0};
    a.last=calloc(f->nv?f->nv:1,sizeof *a.last);
    unsigned pred[128];
    if(a.last){
      (void)air_remove_unreachable_blocks_policy(f,&a,cap);
      for(unsigned i=0;i<4;i++) {
        air_merge_single_pred_blocks_policy(f,&a,pred,1);
        (void)air_remove_unreachable_blocks_policy(f,&a,cap);
      }
      free(a.last);
    }
    st.blocks_removed=before-f->nb;
    if(st.blocks_removed)st.constants+=air_vpe_constants(f);
  }
  return st;
}

static inline AirVpEarlyStats air_vp_early_canonicalize(AirFunction *f) {
  return air_vp_early_canonicalize_policy(f,0);
}
