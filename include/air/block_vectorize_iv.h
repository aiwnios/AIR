/* VPlan recipe source for a pre-tested unsigned countdown. A complete chunk
 * owns n,n-1,...,n-(VF*UF-1); scalar state resumes at n-VF*UF. No observed
 * memory or control effect is skipped. Only modular ADD/XOR may be regrouped.
 * This is a private include of block_vectorize_counted.h. */
typedef struct {
  const AirFunction *f;
  AirVpPlan *p;
  /* Small direct snapshots in the header, e.g. C parameter export homes. */
  unsigned dst[8], src_id[8], nsnap;
  unsigned index_set, acc_set, acc;
  int saw_iv;
} AirVpIv;

static unsigned air_vp_iv_root(const AirVpIv *c, unsigned id) {
  const AirValue *v = c->f->v + id;
  if (v->op != AIR_VGET) return UINT_MAX;
  for (unsigned j = 0; j < c->nsnap; ++j)
    if (v->imm == c->dst[j]) return c->src_id[j];
  return id;
}

/* Require precise local operand roles even when the caller supplied a
 * synthetic function. A private VSET is observable outside the loop too:
 * only the two carried slots and replayable header snapshots are legal. */
static int air_vp_iv_ops(const AirFunction *f, const AirBlock *b, int header) {
  if (b->end <= b->start || b->end-b->start > AIR_CV_MAX_BODY) return 0;
  for (unsigned i=b->start;i<b->end;i++) {
    const AirValue *v=f->v+i;
    if (v->symbol_kind || (v->type!=AIR_U64 && v->type!=AIR_I64 && v->type!=AIR_BOOL))
      return 0;
    int arity=air_arity(v->op);
    if ((arity>=1 && (v->a<b->start || v->a>=i)) ||
        (arity>=2 && (v->b<b->start || v->b>=i))) return 0;
    switch (v->op) {
    case AIR_VGET: case AIR_VSET:
      if (v->imm>=f->nvars || f->vars[v->imm].type!=AIR_U64 || v->type!=AIR_U64 || v->aux)
        return 0;
      break;
    case AIR_COPY:
      if (v->type!=f->v[v->a].type) return 0;
      /* fall through */
    case AIR_IMM: case AIR_NOP:
      if (v->aux) return 0;
      break;
    case AIR_ZERO: case AIR_ICMP:
      if (!header) return 0;
      break;
    case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
      if (header || v->type!=AIR_U64 || v->aux) return 0;
      break;
    default: return 0;
    }
  }
  return 1;
}

static unsigned air_vp_iv_test(const AirFunction *f, unsigned id, int *invert) {
  /* Peel only exact truth copies and comparisons against zero; never erase
   * an integer extension, signed test, or arbitrary boolean expression. */
  for (unsigned j=0;j<12;j++) {
    const AirValue *v=f->v+id;
    if (v->op==AIR_VGET) return (unsigned)v->imm;
    if (v->op==AIR_COPY) { id=v->a; continue; }
    if (v->op==AIR_ZERO) { id=v->a; *invert^=1; continue; }
    if (v->op!=AIR_ICMP) break;
    if ((v->aux==AIR_CC_EQ || v->aux==AIR_CC_NE) &&
        f->v[v->a].op==AIR_IMM && !f->v[v->a].imm) id=v->b;
    else if ((v->aux==AIR_CC_EQ || v->aux==AIR_CC_NE || v->aux==AIR_CC_UGT) &&
             f->v[v->b].op==AIR_IMM && !f->v[v->b].imm) id=v->a;
    else break;
    if (v->aux==AIR_CC_EQ) *invert^=1;
  }
  return UINT_MAX;
}

static int air_vp_iv_expr(AirVpIv *c, unsigned id, AirVpOpnd *out, unsigned depth) {
  const AirFunction *f=c->f;
  AirVpPlan *p=c->p;
  const AirValue *v=f->v+id;
  if (depth>6 || p->nrecipes>=8) return 0;
  if (v->op==AIR_COPY) return air_vp_iv_expr(c,v->a,out,depth+1);
  unsigned bc;
  if (v->op==AIR_IMM) {
    bc=air_vp_add_bcast(p,f,UINT_MAX,v->imm,8,0,0);
  } else if (v->op==AIR_VGET) {
    unsigned src=air_vp_iv_root(c,id);
    if (f->v[src].imm==p->index) {
      *out=(AirVpOpnd){AIR_VPO_IV,0}; c->saw_iv=1; return 1;
    }
    if (f->v[src].imm==c->acc || !air_vp_cloneable(f,src,p,0)) return 0;
    bc=air_vp_add_bcast(p,f,src,0,8,0,0);
  } else {
    int lane=air_scalar_op_to_lane(v->op); /* bounded by air_vp_iv_ops */
    AirVpOpnd a,b;
    if (lane<0 || !air_vp_iv_expr(c,v->a,&a,depth+1) ||
        !air_vp_iv_expr(c,v->b,&b,depth+1)) return 0;
    unsigned tmp=air_vp_alloc_temp(p);
    if (tmp==UINT_MAX) return 0;
    *out=(AirVpOpnd){AIR_VPO_TEMP,tmp};
    return air_vp_emit_recipe(p,(AirVpRecipe){.kind=AIR_VPR_BIN,.width=8,
        .dst=*out,.lhs=a,.rhs=b,.lane=lane});
  }
  *out=(AirVpOpnd){AIR_VPO_BCAST,bc}; return bc!=UINT_MAX;
}

static int air_vp_match_iv(const AirFunction *f, const AirVpCfg *cfg, unsigned head,
                           AirVpPlan *p) {
  const AirBlock *h=f->block+head;
  if (h->exit!=AIR_JNZ) return 0;
  unsigned h_ft = air_jnz_false(h, head);
  if (h_ft>=f->nb || h->target>=f->nb ||
      h->result<h->start || h->result>=h->end || !air_vp_iv_ops(f,h,1)) return 0;
  int inv=0;
  unsigned index=air_vp_iv_test(f,h->result,&inv);
  unsigned body=inv?h_ft:h->target;
  if (index==UINT_MAX || body==head || h->target==head+1 || !body) return 0;
  const AirBlock *b=f->block+body;
  if (b->exit!=AIR_JMP || b->target!=head ||
      !air_vp_cfg_pred_is1(cfg,body,head) || !air_vp_iv_ops(f,b,0)) return 0;
  unsigned preds[3];
  if (air_vp_cfg_preds(cfg,head,preds,3)!=2 ||
      (preds[0]!=body&&preds[1]!=body)) return 0;
  unsigned pre=preds[0]==body ? preds[1] : preds[0];
  const AirBlock *pb=f->block+pre;
  if (!((pb->exit==AIR_JMP&&pb->target==head)||(pb->exit==AIR_NEXT&&pre+1==head)) ||
      !air_vp_cfg_dominates(cfg,f,pre,head)) return 0;
  *p=(AirVpPlan){.fn=f,.iv_only=1,.reverse_index=1,.head=head,.body=body,
      .latch=body,.pre=pre,.index=index,.min_width=8,.max_width=8,.needs_scratch=1,
      .then_blk=UINT_MAX,.else_blk=UINT_MAX};
  if (!air_vp_cfg_natural_loop(cfg,f,head,body,p->members,&p->nmembers) ||
      p->nmembers!=2) return 0;
  AirVpIv c={.f=f,.p=p,.index_set=UINT_MAX,.acc_set=UINT_MAX};
  for (unsigned i=h->start;i<h->end;i++) {
    const AirValue *v=f->v+i;
    if (v->op!=AIR_VSET) continue;
    if (c.nsnap==8 || f->v[v->a].op!=AIR_VGET) return 0;
    for (unsigned j=0;j<c.nsnap;j++) if (c.dst[j]==v->imm) return 0;
    c.dst[c.nsnap]=(unsigned)v->imm; c.src_id[c.nsnap++]=v->a;
  }
  /* Snapshot destinations are disjoint from all header inputs. */
  for (unsigned i=h->start;i<h->end;i++) if (f->v[i].op==AIR_VGET)
    for (unsigned j=0;j<c.nsnap;j++) if (f->v[i].imm==c.dst[j]) return 0;
  for (unsigned i=b->start;i<b->end;i++) {
    const AirValue *v=f->v+i;
    if (v->op!=AIR_VSET) continue;
    for (unsigned j=0;j<c.nsnap;j++) if (v->imm==c.dst[j]) return 0;
    unsigned *set=v->imm==index?&c.index_set:&c.acc_set;
    if (*set!=UINT_MAX) return 0;
    *set=i;
  }
  if (c.index_set==UINT_MAX||c.acc_set==UINT_MAX) return 0;
  c.acc=(unsigned)f->v[c.acc_set].imm;
  /* Reading a just-written root is not the pre-iteration value. SSA reads
   * computed before a store (and disjoint header snapshots) still are. */
  for (unsigned i=b->start;i<b->end;i++) if (f->v[i].op==AIR_VGET &&
      ((f->v[i].imm==index&&i>c.index_set)||(f->v[i].imm==c.acc&&i>c.acc_set))) return 0;
  const AirValue *dec=f->v+f->v[c.index_set].a, *red=f->v+f->v[c.acc_set].a;
  if (dec->op!=AIR_SUB || f->v[dec->b].op!=AIR_IMM || f->v[dec->b].imm!=1) return 0;
  unsigned ix=air_vp_iv_root(&c,dec->a);
  if (ix==UINT_MAX || f->v[ix].imm!=index || (red->op!=AIR_ADD&&red->op!=AIR_XOR)) return 0;
  unsigned val=red->b, seed=air_vp_iv_root(&c,red->a);
  if (seed==UINT_MAX||f->v[seed].imm!=c.acc) { val=red->a; seed=air_vp_iv_root(&c,red->b); }
  AirVpOpnd rhs;
  if (seed==UINT_MAX||f->v[seed].imm!=c.acc||!air_vp_iv_expr(&c,val,&rhs,0)||!c.saw_iv) return 0;
  int lane=red->op==AIR_ADD?AIR_LANE_ADD:AIR_LANE_XOR;
  p->nreds=1;p->reds[0]=(AirVpRed){.acc_slot=c.acc,.width=8,.lane=lane};
  return air_vp_emit_recipe(p,(AirVpRecipe){.kind=AIR_VPR_REDUCE,.width=8,.lane=lane,
       .dst={AIR_VPO_ACC,0},.lhs=rhs}) && air_vp_check_legality(f,p);
}

/* Broadcasts and accumulators use the ordinary resident VPlan slots. The
 * last two slots are the vector IV and its stride. Construct lane identities
 * once, in registers. UNPACK and PERMUTE move bits, not floating values. */
static unsigned air_vp_iv_splat(AirFunction *w, unsigned bytes, unsigned a) {
  return air_vec_emit(w,(AirValue){.op=AIR_V128_SPLAT_RR,.type=AIR_SVEC,
      .vec_bytes=bytes,.a=a,.imm=8});
}
static unsigned air_vp_iv_lane(AirFunction *w, unsigned bytes, int lane,
                               unsigned a, unsigned b, unsigned control) {
  return air_vec_emit(w,(AirValue){.op=AIR_V128_LANE_RR,.type=AIR_SVEC,
      .vec_bytes=bytes,.a=a,.b=b,.aux=lane,.imm=8u|(control<<8)});
}
static void air_vp_iv_init(AirFunction *w, const AirVpPlan *p) {
  unsigned n=air_vec_emit(w,(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=p->index});
  unsigned one=air_vec_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=1});
  unsigned m=air_vec_emit(w,(AirValue){.op=AIR_SUB,.type=AIR_U64,.a=n,.b=one});
  unsigned vb=p->vector_bytes, a=air_vp_iv_splat(w,vb,n), b=air_vp_iv_splat(w,vb,m);
  unsigned iv=air_vp_iv_lane(w,vb,AIR_LANE_UNPACKLO,a,b,0);
  if (vb==32) {
    unsigned two=air_vec_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=2});
    unsigned off=air_vp_iv_splat(w,vb,two);
    unsigned hi=air_vp_iv_lane(w,vb,AIR_LANE_SUB,iv,off,0);
    iv=air_vp_iv_lane(w,vb,AIR_LANE_PERMUTE2F128,iv,hi,0x20);
  }
  air_vp_slot(w,AIR_VSET,w->nvars-2,iv);
  unsigned step=air_vec_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=p->vf});
  air_vp_slot(w,AIR_VSET,w->nvars-1,air_vp_iv_splat(w,vb,step));
}

static unsigned air_vp_iv_operand(AirFunction *w, const AirFunction *f, AirVpOpnd o,
                                  const unsigned *tmp, unsigned iv) {
  if (o.kind==AIR_VPO_IV) return iv;
  if (o.kind==AIR_VPO_TEMP) return tmp[o.idx];
  return o.kind==AIR_VPO_BCAST ? air_vp_slot(w,AIR_VGET,f->nvars+o.idx,0) : UINT_MAX;
}
static unsigned air_vp_iv_chunk(AirFunction *w,const AirFunction *f,const AirVpPlan *p) {
  unsigned iv=air_vp_slot(w,AIR_VGET,w->nvars-2,0), stride=air_vp_slot(w,AIR_VGET,w->nvars-1,0);
  for(unsigned u=0;u<p->uf;u++) {
    unsigned tmp[AIR_VP_MAX_TEMPS];
    for(unsigned j=0;j<p->nrecipes;j++) {
      const AirVpRecipe *r=p->recipes+j;
      unsigned a=air_vp_iv_operand(w,f,r->lhs,tmp,iv);
      int red=r->kind==AIR_VPR_REDUCE;
      unsigned slot=f->nvars+p->nbcasts+u;
      unsigned b=red?air_vp_slot(w,AIR_VGET,slot,0):air_vp_iv_operand(w,f,r->rhs,tmp,iv);
      if (a==UINT_MAX || b==UINT_MAX) return UINT_MAX;
      unsigned v=air_vp_iv_lane(w,p->vector_bytes,r->lane,a,b,0);
      if(red)air_vp_slot(w,AIR_VSET,slot,v);else tmp[r->dst.idx]=v;
    }
    iv=air_vp_iv_lane(w,p->vector_bytes,AIR_LANE_SUB,iv,stride,0);
  }
  air_vp_slot(w,AIR_VSET,w->nvars-2,iv);
  unsigned n=air_vec_emit(w,(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=p->index});
  unsigned step=air_vec_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=p->step});
  unsigned next=air_vec_emit(w,(AirValue){.op=AIR_SUB,.type=AIR_U64,.a=n,.b=step});
  air_vec_emit(w,(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=next,.imm=p->index});
  return next;
}
