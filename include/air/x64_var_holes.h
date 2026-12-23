/* Backward, may-live slot dataflow. Raw SSA temporaries have no CFG edges;
 * VSET and VGET are the definitions/uses that matter across blocks. A slot
 * keeps a stable home on EVERY edge; sharing does not cause edge moves. */
#pragma once
#include "cfg_phi_operands.h"

/* Color previously spilled scalar slots into holes in another slot's
 * existing callee-saved GPR. No new registers, frame observers or implicit
 * clobbers: do nothing unless all edges are explicit and this is the normal
 * SysV scalar path. The ordinary spill policy remains the fallback. */
static unsigned x64_share_var_holes(const AirFunction *f, AirAllocation *a) {
  if (!f->nvars || f->nvars>64 || !f->nb || f->nb>64 || f->nv>32768) return 0;
  uint64_t use[64]={0},def[64]={0},in[64]={0},out[64]={0},succ[64]={0},bad[64]={0};
  uint64_t seen=0,pref[64]={0};
  for(unsigned k=0;k<f->nb;k++) {
    if(!air_cfg_successors(f,k,&succ[k])) return 0;
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++) {
      const AirValue *v=&f->v[i];
      if(v->op!=AIR_VSET && v->op!=AIR_VGET) continue;
      if(v->imm>=f->nvars || v->aux) return 0;
      uint64_t bit=UINT64_C(1)<<v->imm;
      seen |= bit;
      if(v->op==AIR_VSET) {
        def[k]|=bit;
        const AirValue *src=&f->v[v->a];
        if(src->op==AIR_VGET && src->imm<f->nvars &&
           f->vars[src->imm].type==f->vars[v->imm].type &&
           src->type==f->vars[v->imm].type) {
          pref[v->imm]|=UINT64_C(1)<<src->imm; pref[src->imm]|=bit;
        }
      } else if(!(def[k]&bit)) use[k]|=bit;
    }
  }
  for(unsigned pass=0;;pass++) {
    if(pass>f->nb) return 0;
    int changed=0;
    for(unsigned k=f->nb;k--;) {
      uint64_t o=0;
      for(uint64_t e=succ[k];e;e&=e-1) o|=in[__builtin_ctzll(e)];
      uint64_t n=use[k] | (o & ~def[k]);
      changed|=o!=out[k] || n!=in[k]; in[k]=n; out[k]=o;
    }
    if(!changed) break;
  }
  if(in[0]) return 0; /* no implicit or externally supplied initial slots */
  for(unsigned k=0;k<f->nb;k++) {
    uint64_t live=out[k];
    for(unsigned i=f->block[k].end;i-- > f->block[k].start;) {
      const AirValue *v=&f->v[i];
      if(v->op!=AIR_VSET && v->op!=AIR_VGET) continue;
      unsigned d=(unsigned)v->imm; uint64_t bit=UINT64_C(1)<<d;
      if(v->op==AIR_VGET) {live|=bit; continue;}
      /* Even a dead write executes. Never let it overwrite another live slot. */
      live &= ~bit; bad[d]|=live;
      for(uint64_t w=live;w;w&=w-1) bad[__builtin_ctzll(w)]|=bit;
    }
  }
  uint64_t owns[16]={0};
  for(unsigned v=0;v<f->nvars;v++) {
    int r=a->var_reg[v];
    if(r>=0 && !air_is_float_type(f->vars[v].type) && (a->saved_gprs & (1u<<r)))
      owns[r]|=UINT64_C(1)<<v;
  }
  /* A checked join names real reaching VSETs, not the predecessor's
   * condition/result. Prefer an actual typed input slot where present.
   * Cap expensive CFG queries; failed queries simply give no preference. */
  uint64_t edge_pref[64]={0};
  if(f->nb<=16 && f->nv<=256 && a->var_slots) {
    unsigned budget=4;
    for(unsigned k=1;k<f->nb && budget;k++) {
      unsigned npred=0;
      for(unsigned j=0;j<f->nb;j++) npred+=!!(succ[j]&(UINT64_C(1)<<k));
      if(npred<2) continue;
      for(unsigned i=f->block[k].start;i<f->block[k].end && budget;i++) {
        const AirValue *v=&f->v[i];
        if(v->op!=AIR_VGET || a->var_slot[v->imm]<0) continue;
        AirCfgPhiOperands p; --budget;
        if(!air_cfg_query_phi_operands(f,k,i,&p) || p.type!=f->vars[p.slot].type) continue;
        for(unsigned j=0;j<p.count;j++) {
          const AirValue *src=&f->v[p.operands[j].value];
          if(src->op==AIR_VGET && src->imm<f->nvars && src->type==p.type &&
             f->vars[src->imm].type==p.type)
            edge_pref[p.slot]|=UINT64_C(1)<<src->imm;
        }
      }
    }
  }
  unsigned gained=0;
  for(unsigned v=0;v<f->nvars;v++) {
    if(a->var_slot[v]<0 || !(seen & (UINT64_C(1)<<v)) || air_is_float_type(f->vars[v].type)) continue;
    int best=-1,score=-1;
    for(int r=0;r<16;r++) {
      if(!owns[r] || (owns[r]&bad[v])) continue;
      int q=(owns[r]&edge_pref[v])?2:!!(owns[r]&pref[v]);
      if(q>score) {best=r;score=q;} /* never override interference */
    }
    if(best>=0) {owns[best]|=UINT64_C(1)<<v; a->var_reg[v]=best; a->var_slot[v]=-1; gained++;}
  }
  if(gained) {
    unsigned slots=0;
    for(unsigned v=0;v<f->nvars;v++) if(a->var_slot[v]>=0) a->var_slot[v]=(int)slots++;
    a->var_slots=slots;
  }
  return gained;
}

/* A predecessor's last operation writes a scalar slot; the join's first
 * operation is its only read. On these two unconditional edges we can
 * perform the moves straight into the join temporary's allocated GPR:
 * no memory transport, new register reservation, critical-edge surgery,
 * or parallel-copy cycle. Do not extrapolate this proof to general PHIs. */
static void x64_plan_join_moves(const AirFunction *f,const AirAllocation *a,X64Layout *l) {
  if(f->nb<4 || f->nb>16 || f->nvars>64 || f->nv>256 || !f->nvars ||
     !a->seg_off || a->nmoves || l->registered_frame_slots || f->x64_cfi || f->x64_debug) return;
  for(unsigned i=f->block[0].end;i<f->nv;i++) if(f->v[i].op==AIR_ARG) return;
  unsigned budget=4;
  for(unsigned k=1;k<f->nb && budget;k++) {
    const AirBlock *join=&f->block[k];
    if(join->start==join->end) continue;
    unsigned read=join->start;
    const AirValue *v=&f->v[read];
    if(v->op!=AIR_VGET || v->aux || !a->last[read] || air_int_width(v->type)!=64 ||
       v->type!=f->vars[v->imm].type || a->seg_off[read+1]-a->seg_off[read]!=1) continue;
    int r=a->reg[read];if(r<0 || r==a->var_reg[v->imm])continue;
    int ok=1;
    for(unsigned j=0;j<f->nvars;j++)
      if(!air_is_float_type(f->vars[j].type) && a->var_reg[j]==r) ok=0;
    if(!ok) continue;
    unsigned nr=0,nw=0;
    for(unsigned i=0;i<f->nv;i++) if(f->v[i].imm==v->imm) {
      nr+=f->v[i].op==AIR_VGET; nw+=f->v[i].op==AIR_VSET;
    }
    if(nr!=1||nw!=2)continue;
    unsigned preds=0;
    for(unsigned j=0;j<f->nb;j++){uint64_t succ=0;
      if(!air_cfg_successors(f,j,&succ))return;
      if(succ&(UINT64_C(1)<<k))preds++;
    }
    if(preds!=2)continue;
    AirCfgPhiOperands p;--budget;
    if(!air_cfg_query_phi_operands(f,k,read,&p) || p.count!=2 || p.cyclic_graph)continue;
    for(unsigned j=0;j<2;j++) {
      const AirCfgPhiOperand *in=&p.operands[j];
      const AirBlock *b=&f->block[in->pred]; const AirValue *set=&f->v[in->definition];
      if(in->def_block!=in->pred || in->definition+1!=b->end || !a->last[in->definition] ||
         (b->exit!=AIR_NEXT && b->exit!=AIR_JMP) || set->op!=AIR_VSET ||
         set->aux || set->imm!=v->imm || f->v[set->a].type!=v->type)ok=0;
    }
    if(!ok) continue;
    l->phi_end_def[0]=p.operands[0].definition; l->phi_end_def[1]=p.operands[1].definition;
    l->phi_first_read=read;l->phi_reg=r;l->phi_moves=2;return;
  }
}

/* Use surviving slot homes directly. A shared physical register, rather
 * than just a variable ID, is the unit of invalidation. The first, small
 * version only aliases a single-piece temporary with a reserved saved
 * GPR. Adjacent arithmetic feeding VSET can write its final destination
 * directly when it does not overwrite one of its own live inputs. */
static void x64_bind_slot_operands(const AirFunction *f, AirAllocation *a,const X64Layout *l,unsigned leaf_reserved) {
  /* Proven leaf homes are excluded from the temporary pool and from the
   * function's fixed clobbers. Like saved GPRs, they can be aliases as
   * long as no intervening write changes the home; no blanket claim
   * about arbitrary volatile registers or call-crossing values is made. */
  unsigned stable=(unsigned)a->saved_gprs | leaf_reserved;
  if(!a->seg_off || !stable) return;
  /* A move for another value must not disable stable-home forwarding in
   * an entire function. Do not overwrite any home referenced by a pending
   * save or reload. Each bit is per value ID; block aliases cannot collide. */
  unsigned char *moved=NULL;
  if(a->nmoves) {
    moved=calloc((f->nv+7u)/8u,1); if(!moved)return;
    for(unsigned j=0;j<a->nmoves;j++){
      unsigned id=a->seg_moves[j].value;moved[id>>3]|=(unsigned char)(1u<<(id&7));
    }
  }
  for(unsigned k=0;k<f->nb;k++) {
    unsigned write[16];for(unsigned r=0;r<16;r++) write[r]=UINT_MAX;
    for(unsigned i=f->block[k].end;i-- > f->block[k].start;) {
      const AirValue *v=&f->v[i];int r;
      if(l->phi_moves && i==l->phi_first_read) continue;
      if(v->op==AIR_VSET || v->op==AIR_VGET) {
        if(air_is_float_type(f->vars[v->imm].type) || (v->op==AIR_VGET && v->type!=f->vars[v->imm].type))continue;
        r=a->var_reg[v->imm];
      } else if(v->op==AIR_STORE || v->op==AIR_LOAD) {
        /* Only the existing frame promotion proof may supply this home.
         * Do not turn ordinary loads, volatile accesses or addresses into
         * snapshots. The actual LOAD emitter uses the same lookup. */
        r=x64_promoted_frame_reg(f,l,v->a);
        if(v->op==AIR_LOAD && air_is_float_type(v->type))continue;
      } else continue;
      if(r<0 || !(stable & (1u<<r))) continue;
      if(v->op==AIR_VSET || v->op==AIR_STORE) {write[r]=i;continue;}
      if(a->last[i]>write[r] || a->seg_off[i+1]-a->seg_off[i]!=1 ||
         (moved && (moved[i>>3]&(1u<<(i&7))))) continue;
      AirSegment *s=&a->segments[a->seg_off[i]];
      s->reg=a->reg[i]=r;s->spill=a->spill[i]=-1;
    }
  }
  free(moved);
  if(a->nmoves) return;
  for(unsigned k=0;k<f->nb;k++) for(unsigned i=f->block[k].start+1;i<f->block[k].end;i++) {
    const AirValue *set=&f->v[i],*v=&f->v[i-1];
    if(l->phi_moves && (i==l->phi_end_def[0] || i==l->phi_end_def[1])) continue;
    if(set->op!=AIR_VSET || set->a!=i-1 || a->last[i-1]!=i+1 ||
       set->aux || v->type!=f->vars[set->imm].type || air_is_float_type(v->type) ||
       a->seg_off[i]-a->seg_off[i-1]!=1) continue;
    int r=a->var_reg[set->imm];
    if(r<0 || !(a->saved_gprs&(1u<<r))) continue;
    switch(v->op) {
    case AIR_ADD:case AIR_SUB:case AIR_MUL:case AIR_AND:case AIR_OR:case AIR_XOR:break;
    default:continue;
    }
    /* The operands are read at this instruction's position, which may be in a
     * later segment than their defining home. */
    int ra=-1,sa=-1,rb=-1,sb=-1;
    air_home_at(a,v->a,i-1,&ra,&sa);air_home_at(a,v->b,i-1,&rb,&sb);
    if(ra==(int)r || rb==(int)r) continue;
    /* All users must be this VSET. A simultaneous branch/output use would
     * make last greater; separately account for native operand folding. */
    AirSegment *s=&a->segments[a->seg_off[i-1]];
    s->reg=a->reg[i-1]=r;s->spill=a->spill[i-1]=-1;
  }
}
