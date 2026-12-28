/* Ledger of the operands selected before allocation. In particular a SIB
 * operand is not a read of a dead AIR_ADD: price each actual base/index
 * leaf at the consumer, with repeated leaves retained. Post-color peepholes
 * can reduce these costs; the independent original-phi entry proof does not
 * consult this ledger. A unit represents an avoided memory operand; a forced
 * register also avoids a separate scratch reload instruction. */
#pragma once
static int x64ra_read_leaf(X64Ra *p,const AirFunction *f,const AirAllocation *a,
                          const X64Layout *L,unsigned vi,unsigned at,unsigned units,
                          unsigned b,int edge,unsigned depth,unsigned *budget) {
  if(vi>=f->nv)return vi==X64_ADDR_FRAME_BASE||vi==X64_ADDR_NONE;
  if(!*budget||depth>12)return 0;--*budget;
  if(p->map[vi]){
    if(p->pb[vi]!=b||vi>at)return 0;
    ++p->read_count[vi];p->read_units[vi]+=units;
    if(p->read_end[vi]<at+1)p->read_end[vi]=at+1;
    if(edge)p->edge_read[vi]=1;
    p->bank.obj[p->map[vi]].benefit+=(uint64_t)units*x64ra_w(p,b);
    return 1;
  }
  const AirValue *v=f->v+vi;
  if(v->op==AIR_IMM||v->op==AIR_FRAME_ADDR)return 1;
  if(a->spill[vi]==X64_REMAT&&(v->op==AIR_DATA_ADDR||v->op==AIR_SHORT_ADDR||
     v->op==AIR_LADDR))return 1; /* relocation-only recomputation */
  /* The caller uses the terminal read position to prove a mutable alias
   * stays clean. Never accept a missing ordinary value or a folded shape
   * whose actual machine children we cannot enumerate. */
  if(a->spill[vi]>=-1&&a->last[vi])goto unproved;
  const X64AddrPlan *ap=L->n_addr_plans?x64_addr_plan_at(L,vi,0):NULL;
  if(ap&&ap->is_lea){
    return x64ra_read_leaf(p,f,a,L,ap->base,at,2,b,edge,depth+1,budget)&&
           x64ra_read_leaf(p,f,a,L,ap->index,at,2,b,edge,depth+1,budget);
  }
  /* These are the only transparent value trees in this scalar selector.
   * For fallback address markers without a plan, literals have no home;
   * descending the actual ADD/SHL spine recovers base and scaled index. */
  unsigned ids[5],n=0;
  switch(v->op){
  case AIR_LOAD:case AIR_ADD:case AIR_SUB:case AIR_SHL:case AIR_AND:case AIR_OR:
  case AIR_XOR:case AIR_ICMP:case AIR_FCMP:case AIR_COPY:case AIR_MUL:case AIR_SHR:
  case AIR_SAR:case AIR_ZEXT:case AIR_SEXT:case AIR_ZERO:case AIR_NEG:
    n=x64_machine_inputs(v,L,vi,ids);break;
  default:goto unproved;
  }
  for(unsigned j=0;j<n;j++)
    if(!x64ra_read_leaf(p,f,a,L,ids[j],at,units,b,edge,depth+1,budget))return 0;
  return 1;
unproved:
  if(p->trace)fprintf(stderr,"ssa-flow decline unproved leaf vi=%u consumer=%u op=%u spill=%d last=%u\n",
                      vi,at,(unsigned)v->op,a->spill[vi],a->last[vi]);
  return 0;
}
static int x64ra_record_reads(X64Ra *p,const AirFunction *f,const AirAllocation *a,const X64Layout *L){
  unsigned budget=64u*(f->nv+f->nb+32u);
#define RA_READ(v,at,units,edge) do{if(!x64ra_read_leaf(p,f,a,L,(v),(at),(units),b,(edge),0,&budget))return 0;}while(0)
  unsigned nread=0,expanded=0;
  for(unsigned b=0;b<f->nb;b++){
    const AirBlock *bb=f->block+b;
    for(unsigned i=bb->start;i<bb->end;i++){
      const AirValue *v=f->v+i;if(!a->last[i]||a->spill[i]<-1)continue;
      if(p->bind.skip[i]&&v->op==AIR_VSET&&p->edge_of[i]){
        unsigned dst=p->var[v->imm];
        if(p->selected_demand[dst])RA_READ(v->a,i,1,1);
        continue;
      }
      if(p->bind.skip[i])continue;
      if(v->op==AIR_CALL){
        const AirCall *c=f->calls+v->aux;
        if(!c->is_short)RA_READ(v->a,i,2,0);
        if(c->has_vargc_val)RA_READ(c->vargc_val,i,2,0);
        for(unsigned j=0;j<c->nargs;j++)RA_READ(f->call_args[c->arg_start+j].val,i,1,0);
        continue;
      }
      unsigned ids[5],n=x64_machine_inputs(v,L,i,ids);
      const X64AddrPlan *ap=L->n_addr_plans?x64_addr_plan_at(L,i,0):NULL;
      int address=v->op==AIR_LOAD||v->op==AIR_STORE||v->op==AIR_MEMSET_SMALL||
        v->op==AIR_MEMCPY_SMALL||v->op==AIR_PREFETCH;
      for(unsigned j=0;j<n;j++){
        int addr=(ap&&(j<2||ap->is_lea))||(address&&j==0)||
          (v->op==AIR_MEMCPY_SMALL&&j<n-1);
        unsigned units=addr||(!j&&x64ra_lhs(v->op))?2:1;
        if(addr&&ap&&ids[j]<f->nv)++expanded;
        RA_READ(ids[j],i,units,p->edge_of[i]!=0);
      }
    }
    if(air_exit_has_value(bb->exit)){
      unsigned r=bb->result;
      if(a->spill[r]==AIR_MASKED_BRANCH_FUSED){
        AirMaskedBranch m=air_selected_masked_branch(f,bb);
        RA_READ(m.a,bb->end,2,0);if(!m.literal)RA_READ(m.b,bb->end,1,0);
      }else RA_READ(r,bb->end,2,0);
    }
    for(unsigned i=bb->start;i<bb->end;i++)if(p->read_count[i]){
      nread+=p->read_count[i];
      if(p->read_end[i]>a->last[i]){
        unsigned t=p->read_end[i]-1,end=t==bb->end?x64ra_endpos(f,b):x64ra_at(b,t)+3;
        if(!x64ra_use(p,p->map[i],b,end))return 0;
      }
    }
  }
#undef RA_READ
  if(p->trace)fprintf(stderr,"ssa-flow reads=%u planned-address-leaves=%u residual=%.8g\n",nread,expanded,p->freq.tail_mass);
  return 1;
}
