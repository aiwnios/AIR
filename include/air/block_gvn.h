/* Dominator-scoped value reuse. AIR operands are local to a block: a GVN
 * match is not itself an available value. Reuse an existing addressless
 * compiler slot only after its sole defining VSET, in its dominance scope.
 * Never introduce an inter-block operand, materialization, or memory read. */
#pragma once
#include "block_ssa.h"

enum { AIR_GVN_NV=512, AIR_GVN_SLOTS=128, AIR_GVN_HASH=1024, AIR_GVN_PROBES=16 };
typedef struct {
  uint64_t imm;
  uint16_t op, type, lhs, rhs;
} AirGvnKey;
typedef struct {
  AirGvnKey keys[AIR_GVN_NV+1];      /* indexed by the first value's index+1 */
  uint16_t hash[AIR_GVN_HASH], name[AIR_GVN_NV];
  uint16_t carrier[AIR_GVN_NV+1], slot_name[AIR_GVN_SLOTS];
  uint8_t stores[AIR_GVN_SLOTS], writer[AIR_GVN_SLOTS];
  uint64_t children[AIR_CFG_MAX_BLOCKS];
  unsigned replacements;
} AirGvn;

static inline unsigned air_gvn_intern(AirGvn *g, AirGvnKey key, unsigned fresh) {
  uint32_t h=(uint32_t)key.imm ^ (uint32_t)(key.imm>>32);
  h=(h*16777619u ^ key.lhs)*16777619u ^ key.rhs;
  h=(h*16777619u ^ key.op)*16777619u ^ key.type;
  for(unsigned j=0;j<AIR_GVN_PROBES;j++) {
    unsigned at=(h+j)&(AIR_GVN_HASH-1), id=g->hash[at];
    if(!id){g->hash[at]=(uint16_t)fresh;g->keys[fresh]=key;return fresh;}
    const AirGvnKey *k=&g->keys[id];
    if(k->op==key.op && k->type==key.type && k->lhs==key.lhs &&
       k->rhs==key.rhs && k->imm==key.imm)return id;
  }
  return fresh; /* A hash collision budget miss loses only an optimization. */
}

static inline void air_gvn_visit(AirFunction *f, AirGvn *g, unsigned block) {
  const AirBlock *b=&f->block[block];
  for(unsigned i=b->start;i<b->end;i++) {
    AirValue *v=&f->v[i];unsigned id=i+1;
    g->name[i]=(uint16_t)id; /* opaque definitions always get distinct names */
    if(v->symbol_kind||(!air_int_width(v->type) && v->type!=AIR_BOOL))continue;
    if(v->op==AIR_VSET || v->op==AIR_VGET) {
      unsigned s=(unsigned)v->imm;
      if(g->stores[s]!=1 || f->vars[s].type!=v->type)continue;
      if(v->op==AIR_VGET) {
        if(g->slot_name[s])g->name[i]=g->slot_name[s];
      } else if(f->v[v->a].type==v->type) {
        unsigned n=g->name[v->a];
        g->slot_name[s]=(uint16_t)n;
        if(!g->carrier[n])g->carrier[n]=(uint16_t)(s+1);
      }
      continue;
    }
    AirGvnKey k={.op=(uint16_t)v->op,.type=(uint16_t)v->type};
    if(v->op==AIR_IMM || v->op==AIR_FRAME_ADDR) {
      k.imm=v->imm;g->name[i]=(uint16_t)air_gvn_intern(g,k,id);continue;
    }
    if(v->op==AIR_COPY && !v->aux && f->v[v->a].type==v->type) {
      g->name[i]=g->name[v->a];continue;
    }
    unsigned arity=2;
    switch(v->op) {
    case AIR_ADD:case AIR_SUB:case AIR_MUL:case AIR_AND:case AIR_OR:case AIR_XOR:
      if(v->aux || !air_int_width(v->type))continue;
      break;
    case AIR_BNOT:case AIR_NEG:case AIR_ZERO:
      if(v->aux)continue;
      arity=1;break;
    case AIR_SEXT:case AIR_ZEXT:
      if(v->aux!=1 && v->aux!=2 && v->aux!=4)continue;
      k.imm=(unsigned)v->aux;arity=1;break;
    case AIR_ICMP:
      if((unsigned)v->aux>AIR_CC_UGE)continue;
      k.imm=(unsigned)v->aux;break;
    default:continue;
    }
    if(!air_int_width(f->v[v->a].type) && f->v[v->a].type!=AIR_BOOL)continue;
    k.lhs=g->name[v->a];
    if(arity==2){
      if(!air_int_width(f->v[v->b].type) && f->v[v->b].type!=AIR_BOOL)continue;
      k.rhs=g->name[v->b];
      if(v->op!=AIR_SUB && v->op!=AIR_ICMP && k.lhs>k.rhs &&
         f->v[v->a].type==f->v[v->b].type){
        uint16_t t=k.lhs;k.lhs=k.rhs;k.rhs=t;
      }
    }
    unsigned n=air_gvn_intern(g,k,id);g->name[i]=(uint16_t)n;
    if(!g->carrier[n])continue;
    unsigned s=g->carrier[n]-1;
    if(g->writer[s]==block)continue; /* leave same-block CSE to the AEGraph */
    *v=(AirValue){.op=AIR_VGET,.type=v->type,.imm=s,.line=v->line,.debug_location=v->debug_location};
    f->vars[s].uses++;g->replacements++;
  }
  uint64_t children=g->children[block];
  while(children)air_gvn_visit(f,g,air_cfg_take(&children));
  /* Single definitions make rollback exact. A sibling cannot see a slot
   * just because an expression with the same value number occurred here. */
  for(unsigned i=b->start;i<b->end;i++)if(f->v[i].op==AIR_VSET) {
    unsigned s=(unsigned)f->v[i].imm, n=g->slot_name[s];
    if(n && g->carrier[n]==s+1)g->carrier[n]=0;
    g->slot_name[s]=0;
  }
}

/* For indirect graphs, derive dominance by exact finite-set intersection
 * rather than assuming a reducible graph. Any block on a cycle is excluded
 * from the once-defined carrier cohort, including irreducible SCCs. */
static inline int air_gvn_indirect_cfg(const AirFunction *f,AirCfg *cfg,uint64_t *loops) {
  unsigned *targets=NULL,nt=0;
  if(!air_ssa_indirect_targets(f,&targets,&nt)||!nt){free(targets);return 0;}
  AirSsaEdges g;
  int ok=air_ssa_edges_targets(f,&g,targets,nt);free(targets);
  if(!ok)return 0;
  uint64_t dom[AIR_CFG_MAX_BLOCKS]={0},reach[AIR_CFG_MAX_BLOCKS]={0};
  cfg->reachable=g.reachable;cfg->idom[0]=0;*loops=0;
  for(unsigned k=0;k<f->nb;k++)if(g.reachable&air_cfg_bit(k)){
    dom[k]=k?g.reachable:1;reach[k]=g.succ[k]&g.reachable;
  }
  int changed=1;
  for(unsigned round=0;changed&&round<AIR_CFG_MAX_BLOCKS;round++){
    changed=0;
    for(unsigned k=1;k<f->nb;k++)if(g.reachable&air_cfg_bit(k)){
      uint64_t pred=g.pred[k]&g.reachable,meet=g.reachable;
      while(pred)meet&=dom[air_cfg_take(&pred)];
      meet|=air_cfg_bit(k);changed|=meet!=dom[k];dom[k]=meet;
    }
  }
  if(changed)return 0;
  for(unsigned k=0;k<f->nb;k++)if(g.reachable&air_cfg_bit(k))
    for(unsigned j=0;j<f->nb;j++)if(reach[j]&air_cfg_bit(k))reach[j]|=reach[k];
  for(unsigned k=0;k<f->nb;k++)if(g.reachable&air_cfg_bit(k)){
    if(reach[k]&air_cfg_bit(k))*loops|=air_cfg_bit(k);
    if(k){
      uint64_t strict=dom[k]&~air_cfg_bit(k);
      unsigned best=0,depth=0;
      while(strict){unsigned p=air_cfg_take(&strict),d=__builtin_popcountll(dom[p]);
        if(d>depth){depth=d;best=p;}}
      if(!depth)return 0;
      cfg->idom[k]=(uint8_t)best;
    }
  }
  return 1;
}

static inline unsigned air_gvn_existing_slots_policy(AirFunction *f,int indirect) {
  if(!f || f->nb<2 || f->nb>AIR_CFG_MAX_BLOCKS || !f->nv || f->nv>AIR_GVN_NV ||
     !f->nvars || f->nvars>AIR_GVN_SLOTS || !f->vars || !f->block || !f->v ||
     (!indirect&&f->nasms) || f->npins || f->ncalls || f->has_setjmp || f->nswitches ||
     f->ncir_hazard_certs || f->block_counts || f->branch_prob ||
     f->x64_cfi || f->x64_debug || f->is_vararg || !air_valid(f))return 0;
  AirCfg cfg;
  uint64_t loops=0;
  if(indirect){if(!air_gvn_indirect_cfg(f,&cfg,&loops))return 0;}
  else if(!air_cfg_analyze_predecessors(f,&cfg,NULL))return 0;
  AirGvn g={0};
  /* A single syntactic store in a loop can have many dynamic values. Only
   * number snapshots assigned outside every natural loop. Such a definition
   * executes at most once in an admitted reducible CFG. Reuse inside a loop
   * is fine if a dominating, once-defined carrier already holds the result. */
  if(!indirect){uint64_t headers=cfg.headers;
    while(headers)loops|=cfg.members[air_cfg_take(&headers)];}
  uint64_t blocks=cfg.reachable;
  while(blocks){
    unsigned k=air_cfg_take(&blocks);
    if(k)g.children[cfg.idom[k]]|=air_cfg_bit(k);
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++)
      if(f->v[i].op==AIR_VSET) {
        unsigned s=(unsigned)f->v[i].imm;
        if(loops&air_cfg_bit(k))g.stores[s]=2;
        else if(g.stores[s]<2)g.stores[s]++;
        g.writer[s]=(uint8_t)k;
      }
  }
  air_gvn_visit(f,&g,0);
  return g.replacements;
}

static inline unsigned air_gvn_existing_slots(AirFunction *f) {
  return air_gvn_existing_slots_policy(f,0);
}
static inline unsigned air_gvn_indirect_existing_slots(AirFunction *f) {
  return air_gvn_existing_slots_policy(f,1);
}
