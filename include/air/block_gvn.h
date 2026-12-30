/* Dominator-scoped value reuse. AIR operands are local to a block: a GVN
 * match is not itself an available value. Reuse an existing addressless
 * compiler slot only after its sole defining VSET, in its dominance scope.
 * Never introduce an inter-block operand, materialization, or memory read. */
#pragma once
#include "block_ssa.h"

enum { AIR_GVN_NV=512, AIR_GVN_SLOTS=128, AIR_GVN_HASH=1024, AIR_GVN_PROBES=16 };
typedef struct {
  uint64_t imm;
  uint16_t op, type;
  AirValueId lhs,rhs;
} AirGvnKey;
typedef struct {
  AirGvnKey *keys;
  AirValueId *hash,*name,*slot_name;
  AirSlotId *carrier;
  AirBlockId *writer;
  uint8_t *stores;
  unsigned mask;
  uint64_t children[AIR_CFG_MAX_BLOCKS];
  unsigned replacements;
} AirGvn;

static inline unsigned air_gvn_intern(AirGvn *g, AirGvnKey key, unsigned fresh) {
  uint32_t h=(uint32_t)key.imm ^ (uint32_t)(key.imm>>32);
  h=(h*16777619u ^ key.lhs)*16777619u ^ key.rhs;
  h=(h*16777619u ^ key.op)*16777619u ^ key.type;
  for(unsigned j=0;j<AIR_GVN_PROBES;j++) {
    unsigned at=(h+j)&g->mask, id=g->hash[at];
    if(!id){g->hash[at]=fresh;g->keys[fresh]=key;return fresh;}
    const AirGvnKey *k=&g->keys[id];
    if(k->op==key.op && k->type==key.type && k->lhs==key.lhs &&
       k->rhs==key.rhs && k->imm==key.imm)return id;
  }
  return fresh; /* A hash collision budget miss loses only an optimization. */
}

static inline void air_gvn_enter(AirFunction *f, AirGvn *g, unsigned block) {
  const AirBlock *b=&f->block[block];
  for(unsigned i=b->start;i<b->end;i++) {
    AirValue *v=&f->v[i];unsigned id=i+1;
    g->name[i]=id; /* opaque definitions always get distinct names */
    if(v->symbol_kind||(!air_int_width(v->type) && v->type!=AIR_BOOL))continue;
    if(v->op==AIR_VSET || v->op==AIR_VGET) {
      unsigned s=(unsigned)v->imm;
      if(g->stores[s]!=1 || f->vars[s].type!=v->type)continue;
      if(v->op==AIR_VGET) {
        if(g->slot_name[s])g->name[i]=g->slot_name[s];
      } else if(f->v[v->a].type==v->type) {
        unsigned n=g->name[v->a];
        g->slot_name[s]=n;
        if(!g->carrier[n])g->carrier[n]=s+1;
      }
      continue;
    }
    AirGvnKey k={.op=(uint16_t)v->op,.type=(uint16_t)v->type};
    if(v->op==AIR_IMM || v->op==AIR_FRAME_ADDR) {
      k.imm=v->imm;g->name[i]=air_gvn_intern(g,k,id);continue;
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
      if(air_op_commutes(v->op,v->aux) && k.lhs>k.rhs &&
         f->v[v->a].type==f->v[v->b].type){
        AirValueId t=k.lhs;k.lhs=k.rhs;k.rhs=t;
      }
    }
    unsigned n=air_gvn_intern(g,k,id);g->name[i]=n;
    if(!g->carrier[n])continue;
    unsigned s=g->carrier[n]-1;
    if(g->writer[s]==block)continue; /* leave same-block CSE to the AEGraph */
    *v=(AirValue){.op=AIR_VGET,.type=v->type,.imm=s,.line=v->line,.debug_location=v->debug_location};
    f->vars[s].uses++;g->replacements++;
  }
}

static inline void air_gvn_leave(AirFunction *f, AirGvn *g, unsigned block) {
  const AirBlock *b=&f->block[block];
  /* Single definitions make rollback exact. A sibling cannot see a slot
   * just because an expression with the same value number occurred here. */
  for(unsigned i=b->start;i<b->end;i++)if(f->v[i].op==AIR_VSET) {
    unsigned s=(unsigned)f->v[i].imm, n=g->slot_name[s];
    if(n && g->carrier[n]==s+1)g->carrier[n]=0;
    g->slot_name[s]=0;
  }
}

static inline void air_gvn_visit(AirFunction *f,AirGvn *g,unsigned block){
  air_gvn_enter(f,g,block);
  uint64_t children=g->children[block];
  while(children)air_gvn_visit(f,g,air_cfg_take(&children));
  air_gvn_leave(f,g,block);
}

static inline unsigned air_gvn_wide(AirFunction *f, int indirect, AirFlow *cfg) {
  unsigned hash = 1, m = f->nv, s = f->nvars;
  AirGvn g = {0};
  if (!s)
    return 0;
  if (!(air_flow_sparse_dispatch(f)?air_flow_dispatch_cfg(f,cfg,indirect,0):
        indirect ? air_flow_indirect(f, cfg) : air_flow_prepare(f, cfg)))
    return 0;
  while (hash < 2 * m)
    hash *= 2;
  g.mask = hash - 1;
  g.keys = calloc(1, (m + 1) * sizeof *g.keys + (hash + 2 * m + 1 + 2 * s) * sizeof(uint32_t) + s);
  if (!g.keys)
    goto done;
  g.hash = (AirValueId *)(g.keys + m + 1);
  g.name = g.hash + hash;
  g.carrier = g.name + m;
  g.slot_name = g.carrier + m + 1;
  g.writer = g.slot_name + s;
  g.stores = (uint8_t *)(g.writer + s);
  air_flow_writers(f, cfg, g.writer);
  for (unsigned slot = 0; slot < s; slot++)
    if (g.writer[slot]) {
      g.stores[slot] = 1;
      g.writer[slot] = cfg->block[g.writer[slot] - 1];
    }
  unsigned top = 0;
  cfg->queue[top++] = 0;
  memcpy(cfg->tail, cfg->child, cfg->n * sizeof *cfg->tail);
  air_gvn_enter(f, &g, 0);
  while (top) {
    unsigned k = cfg->queue[top - 1], v = cfg->tail[k];
    if (v == AIR_FLOW_NONE) {
      if (k < f->nb)
        air_gvn_leave(f, &g, k);
      top--;
      continue;
    }
    cfg->tail[k] = cfg->next[v];
    cfg->queue[top++] = v;
    if (v < f->nb)
      air_gvn_enter(f, &g, v);
  }
done:
  free(g.keys);
  return g.replacements;
}

static inline unsigned air_gvn_cached(AirFunction *f,int indirect,AirFlow *flow) {
  /* Indirect graphs (JMPI) and large/complex functions use the shared
   * Lengauer-Tarjan + Kosaraju AirFlow solver instead of an O(N^3) bitset. */
  if(indirect) {
    if(!f || f->nb<2 || !f->nvars) return 0;
    if(flow) return air_gvn_wide(f,1,flow);
    AirFlow local_flow={0};
    unsigned n=air_gvn_wide(f,1,&local_flow);
    air_flow_free(&local_flow);
    return n;
  }
  if(flow && f && f->nb>=2 && (f->nb>AIR_CFG_MAX_BLOCKS || f->nv>AIR_GVN_NV ||
     f->nvars>AIR_GVN_SLOTS || f->ncalls || f->nswitches) && (air_flow_sparse_dispatch(f)||air_flow_enabled()))
    return air_gvn_wide(f,0,flow);
  if(!f || f->nb<2 || f->nb>AIR_CFG_MAX_BLOCKS || !f->nv || f->nv>AIR_GVN_NV ||
     !f->nvars || f->nvars>AIR_GVN_SLOTS || !f->vars || !f->block || !f->v ||
     f->nasms || f->npins || f->ncalls || f->has_setjmp || f->nswitches ||
     f->ncir_hazard_certs || f->block_counts || f->branch_prob ||
     f->x64_cfi || f->x64_debug || f->is_vararg || (!f->skip_verify && !air_valid(f)))return 0;
  AirCfg cfg;
  if(!air_cfg_analyze_predecessors(f,&cfg,NULL))return 0;
  AirGvnKey keys[AIR_GVN_NV+1];
  AirValueId hash[AIR_GVN_HASH]={0},name[AIR_GVN_NV],slot_name[AIR_GVN_SLOTS]={0};
  AirSlotId carrier[AIR_GVN_NV+1]={0};
  AirBlockId writer[AIR_GVN_SLOTS];
  uint8_t stores[AIR_GVN_SLOTS]={0};
  AirGvn g={.keys=keys,.hash=hash,.name=name,.carrier=carrier,.slot_name=slot_name,
            .writer=writer,.stores=stores,.mask=AIR_GVN_HASH-1};
  /* A single syntactic store in a loop can have many dynamic values. Only
   * number snapshots assigned outside every natural loop. Such a definition
   * executes at most once in an admitted reducible CFG. Reuse inside a loop
   * is fine if a dominating, once-defined carrier already holds the result. */
  uint64_t loops=0, headers=cfg.headers;
  while(headers)loops|=cfg.members[air_cfg_take(&headers)];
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

static inline unsigned air_gvn_existing_slots_policy(AirFunction *f,int indirect){
  AirFlow flow={0};
  unsigned n=air_gvn_cached(f,indirect,&flow);
  air_flow_free(&flow);return n;
}
static inline unsigned air_gvn_existing_slots(AirFunction *f) {
  return air_gvn_existing_slots_policy(f,0);
}
static inline unsigned air_gvn_indirect_existing_slots(AirFunction *f) {
  return air_gvn_existing_slots_policy(f,1);
}
