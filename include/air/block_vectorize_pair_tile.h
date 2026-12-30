/* Guarded fixed two-stripe tile for a previously proven paired-lane VPlan.
 * Deliberately match only a five-block nest: H -> P -> h -> b -> h;
 * h -> L -> H. No name, source location, fixed AirVar, or ABI argument
 * number participates in the proof. The original one-stripe guard, its
 * vector path and its sequential fallback remain intact. */

typedef struct {
  unsigned h, pre, ih, ib, latch;
  unsigned j, n, d, x, k;
} AirPairTile;

static int air_pt_region_writes(const AirFunction *f, const AirPairTile *s, unsigned slot) {
  unsigned bs[5] = {s->h, s->pre, s->ih, s->ib, s->latch};
  for (unsigned z = 0; z < 5; ++z) {
    const AirBlock *b = f->block + bs[z];
    for (unsigned i = b->start; i < b->end; ++i)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) return 1;
  }
  return 0;
}

static int air_pt_get(const AirFunction *f, unsigned id, unsigned *slot) {
  if (id >= f->nv) return 0;
  const AirValue *v = f->v + id;
  if (v->op != AIR_VGET || v->type != AIR_U64 || v->aux || v->symbol_kind ||
      v->imm >= f->nvars || f->vars[v->imm].type != AIR_U64) return 0;
  *slot = (unsigned)v->imm;
  return 1;
}

static int air_pt_imm(const AirFunction *f, unsigned id, uint64_t *n) {
  if (id >= f->nv) return 0;
  const AirValue *v = f->v + id;
  if (v->op != AIR_IMM || air_int_width(v->type) != 64 || v->aux || v->symbol_kind) return 0;
  *n = v->imm;
  return 1;
}

/* Slope dE/dj of an exact unsigned affine expression modulo 2^64.
 * All other leaves must be immutable throughout the whole stripe loop.
 * Deliberately no narrow conversions, dynamic multiplies or memory reads. */
static int air_pt_slope(const AirFunction *f, const AirPairTile *s, unsigned id,
                        unsigned depth, unsigned *slope) {
  if (depth > 10 || id >= f->nv) return 0;
  const AirValue *v = f->v + id;
  if (air_int_width(v->type) != 64 || v->symbol_kind || v->aux) return 0;
  unsigned slot, a, b;
  uint64_t c;
  switch (v->op) {
  case AIR_ARG: case AIR_IMM: *slope = 0; return 1;
  case AIR_VGET:
    if (!air_pt_get(f, id, &slot) || (slot != s->j && air_pt_region_writes(f, s, slot))) return 0;
    *slope = slot == s->j; return 1;
  case AIR_COPY: return air_pt_slope(f, s, v->a, depth + 1, slope);
  case AIR_ADD:
    if (!air_pt_slope(f,s,v->a,depth+1,&a) || !air_pt_slope(f,s,v->b,depth+1,&b) ||
        a+b > 64) return 0;
    *slope = a+b; return 1;
  case AIR_MUL: case AIR_SHL: {
    unsigned base = v->a;
    if (!air_pt_imm(f, v->b, &c)) {
      if (v->op != AIR_MUL || !air_pt_imm(f, v->a, &c)) return 0;
      base = v->b;
    }
    if (v->op == AIR_SHL) { if (c > 6) return 0; c = UINT64_C(1) << c; }
    if (c > 64 || !air_pt_slope(f, s, base, depth+1, &a) || a*c > 64) return 0;
    *slope = a*(unsigned)c; return 1;
  }
  default: return 0;
  }
}

static int air_pt_match(const AirFunction *f, const AirVpPlan *p, AirVpCfg *g, AirPairTile *s) {
  if (!p->has_const_trip || p->const_trip != 8 || p->has_start || p->append_mode ||
      p->nrecipes != 1 || p->body != p->latch || p->nmembers != 2 ||
      p->nreds || p->nbcasts || p->has_if_conv || p->is_countdown || p->is_search ||
      p->vector_bytes != 16 || p->iv_narrow_sign || !p->nrt_checks ||
      p->index >= f->nvars || f->vars[p->index].type != AIR_U64) return 0;
  const AirVpRecipe *r = p->recipes;
  if (r->kind != AIR_VPR_BIN || r->width != 8 ||
      (r->lane != AIR_LANE_PAIR_ADD64 && r->lane != AIR_LANE_PAIR_MUL32) ||
      r->dst.kind != AIR_VPO_MEM || r->lhs.kind != AIR_VPO_MEM || r->rhs.kind != AIR_VPO_MEM) return 0;
  s->pre=p->pre; s->ih=p->head; s->ib=p->body;
  s->latch = f->block[s->ih].exit == AIR_JNZ ? air_jnz_false(&f->block[s->ih], s->ih) : UINT_MAX;
  if (s->latch >= f->nb || f->block[s->ih].exit != AIR_JNZ ||
      f->block[s->ih].target != s->ib || f->block[s->ib].exit != AIR_JMP ||
      f->block[s->ib].target != s->ih || f->block[s->pre].exit != AIR_JMP ||
      f->block[s->pre].target != s->ih ||
      !air_vp_cfg_pred_is1(g,s->latch,s->ih) ||
      air_vp_cfg_preds(g,s->pre,&s->h,1) != 1) return 0;
  const AirBlock *h=f->block+s->h, *l=f->block+s->latch, *pre=f->block+s->pre;
  unsigned bs[5] = {s->h,s->pre,s->ih,s->ib,s->latch};
  for (unsigned z=0; z<5; ++z)
    for (unsigned t=0; t<z; ++t) if (bs[z]==bs[t]) return 0;
  if (h->exit != AIR_JNZ || h->target != s->pre || l->exit != AIR_JMP || l->target != s->h ||
      !air_vp_cfg_dominates(g,f,s->h,s->latch) ||
      !air_vp_cfg_pred_is1(g,s->ib,s->ih) || !air_vp_cfg_pred_is2(g,s->ih,s->ib,s->pre)) return 0;
  unsigned h_ft = air_jnz_false(h, s->h);
  for (unsigned z=0; z<5; ++z) if (h_ft==bs[z]) return 0; /* false arm leaves nest */
  unsigned rel; int inv;
  if (!air_cv_relation(f,h->result,&rel,&inv) || inv) return 0;
  const AirValue *cmp=f->v+rel;
  if (cmp->op!=AIR_ICMP || cmp->aux!=AIR_CC_ULT ||
      !air_pt_get(f,cmp->a,&s->j) || !air_pt_get(f,cmp->b,&s->n) ||
      !air_pt_get(f,p->accesses[r->dst.idx].base_id,&s->d) ||
      !air_pt_get(f,p->accesses[r->lhs.idx].base_id,&s->x) ||
      !air_pt_get(f,p->accesses[r->rhs.idx].base_id,&s->k)) return 0;
  unsigned slots[6]={s->j,s->n,s->d,s->x,s->k,p->index};
  for (unsigned z=0; z<6; ++z)
    for (unsigned t=0; t<z; ++t) if (slots[z]==slots[t]) return 0;
  if (air_pt_region_writes(f,s,s->n) || air_pt_region_writes(f,s,s->d)) return 0;
  unsigned ndx=0,nx=0,nk=0,nj=0;
  for (unsigned z=0; z<5; ++z) {
    const AirBlock *b=f->block+bs[z];
    for (unsigned i=b->start; i<b->end; ++i) {
      const AirValue *v=f->v+i;
      if (v->op!=AIR_VSET) {
        if (bs[z]!=s->ib && !air_vp_pair_pure(v)) return 0;
        continue;
      }
      if (v->aux || v->symbol_kind || v->imm>=f->nvars) return 0;
      unsigned slot=(unsigned)v->imm;
      if (slot==s->j) {
        if (b!=l || nj++) return 0;
        const AirValue *add=f->v+v->a; uint64_t one=0; unsigned u;
        if (add->op!=AIR_ADD || add->type!=AIR_U64 ||
            !((air_pt_get(f,add->a,&u)&&u==s->j&&air_pt_imm(f,add->b,&one)&&one==1) ||
              (air_pt_get(f,add->b,&u)&&u==s->j&&air_pt_imm(f,add->a,&one)&&one==1))) return 0;
      } else if (slot==s->x || slot==s->k) {
        unsigned slope;
        if (b!=pre || !air_pt_slope(f,s,v->a,0,&slope) ||
            (slot==s->x ? nx++ || slope!=64 : nk++ || slope!=8)) return 0;
      } else if (slot==p->index) {
        if (b==pre) { uint64_t zero; if (ndx++ || !air_pt_imm(f,v->a,&zero) || zero) return 0; }
        else if (bs[z]!=s->ib) return 0;
      } else if (bs[z]!=s->ib) return 0;
      /* Generated code reconstructs j and i. Other skipped private writes
       * (including the cached X/K bases and an inner-loop IV alias) must be dead. */
      if (slot!=s->j && slot!=p->index && air_vp_slot_live_at(f,g,s->latch,slot)) return 0;
    }
  }
  return nj==1 && ndx==1 && nx==1 && nk==1;
}

/* Saturation keeps future recipe extensions from writing past the trial.
 * A saturated clone is always discarded, even if later emissions are dead. */
static unsigned air_pt_emit(AirFunction *w, AirValue v) {
  if (w->nv >= w->vcap) return UINT_MAX;
  return air_vec_emit(w,v);
}
static unsigned air_pt_const(AirFunction *w, uint64_t n) {
  return air_pt_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=n});
}
static unsigned air_pt_slot(AirFunction *w,unsigned slot) {
  return air_pt_emit(w,(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=slot});
}
static unsigned air_pt_op(AirFunction *w,AirOp op,unsigned a,unsigned b) {
  return air_pt_emit(w,(AirValue){.op=op,.type=AIR_U64,.a=a,.b=b});
}
static unsigned air_pt_cmp(AirFunction *w,int cc,unsigned a,unsigned b) {
  return air_pt_emit(w,(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=a,.b=b,.aux=cc});
}
static unsigned air_pt_bool(AirFunction *w,AirOp op,unsigned a,unsigned b) {
  return air_pt_emit(w,(AirValue){.op=op,.type=AIR_BOOL,.a=a,.b=b});
}
static unsigned air_pt_offset(AirFunction *w,unsigned a,unsigned off) {
  return off ? air_pt_op(w,AIR_ADD,a,air_pt_const(w,off)) : a;
}
static unsigned air_pt_load(AirFunction *w,unsigned a,unsigned off) {
  return air_pt_emit(w,(AirValue){.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=16,.a=air_pt_offset(w,a,off)});
}
static unsigned air_pt_rr(AirFunction *w,unsigned lane,unsigned a,unsigned b) {
  return air_pt_emit(w,(AirValue){.op=AIR_V128_LANE_RR,.type=AIR_SVEC,.vec_bytes=16,.imm=8,.aux=(int)lane,.a=a,.b=b});
}
static unsigned air_pt_overlap(AirFunction *w,unsigned a,unsigned end_a,unsigned b,unsigned end_b) {
  unsigned a_before_end=air_pt_cmp(w,AIR_CC_ULT,a,end_b);
  unsigned b_before_end=air_pt_cmp(w,AIR_CC_ULT,b,end_a);
  return air_pt_bool(w,AIR_AND,a_before_end,b_before_end);
}
/* Arithmetic-only classifier: no range may wrap and an off-by-one
 * on either side of a stripe must take the original fallback. */
static unsigned air_pt_bad_count(AirFunction *w,unsigned j,unsigned n,unsigned stripes){
  unsigned bad=air_pt_cmp(w,AIR_CC_UGT,j,n);
  unsigned remaining=air_pt_op(w,AIR_SUB,n,j);
  bad=air_pt_bool(w,AIR_OR,bad,air_pt_cmp(w,AIR_CC_ULT,remaining,air_pt_const(w,stripes)));
  return bad;
}
static unsigned air_pt_bad_ranges(AirFunction *w,unsigned d,unsigned x,unsigned k,unsigned stripes,unsigned bad) {
  unsigned bases[3]={d,x,k},sizes[3]={64,64u*stripes,64u+8u*(stripes-1u)},ends[3];
  for (unsigned i=0;i<3;i++){
    unsigned wraps=air_pt_cmp(w,AIR_CC_UGT,bases[i],air_pt_const(w,UINT64_MAX-sizes[i]));
    bad=bad==UINT_MAX ? wraps : air_pt_bool(w,AIR_OR,bad,wraps);
    ends[i]=air_pt_offset(w,bases[i],sizes[i]);
  }
  bad=air_pt_bool(w,AIR_OR,bad,air_pt_overlap(w,d,ends[0],x,ends[1]));
  bad=air_pt_bool(w,AIR_OR,bad,air_pt_overlap(w,d,ends[0],k,ends[2]));
  return bad;
}
static unsigned air_pt_bad(AirFunction *w,unsigned j,unsigned n,unsigned d,unsigned x,unsigned k,unsigned stripes){
  unsigned cnt=air_pt_bad_count(w,j,n,stripes);
  return air_pt_bad_ranges(w,d,x,k,stripes,cnt);
}
/* Append a tile that falls back to one existing guard by block ID.
 * No originals are cloned by this helper. The entry and exit use only
 * block-local AIR values; t/p are shared, immutable legality certificates. */
static void air_pt_append(AirFunction *q,const AirPairTile *t,const AirVpPlan *p,
                          unsigned stripes,unsigned otherwise,unsigned latch,
                          int prechecked_count) {
  unsigned start=q->nv;
  unsigned j=prechecked_count?0:air_pt_slot(q,t->j),n=prechecked_count?0:air_pt_slot(q,t->n),d=air_pt_slot(q,t->d);
  unsigned x=air_pt_slot(q,t->x),k=air_pt_slot(q,t->k);
  unsigned bad=prechecked_count ? air_pt_bad_ranges(q,d,x,k,stripes,UINT_MAX)
                                  : air_pt_bad(q,j,n,d,x,k,stripes);
  /* The failed guard takes its established fallback, which performs its own
   * checks. Fresh blocks import private slots anew across their entry edge. */
  q->block[q->nb++]=(AirBlock){.start=start,.end=q->nv,.result=bad,.target=otherwise,.exit=AIR_JNZ};
  start=q->nv;d=air_pt_slot(q,t->d);x=air_pt_slot(q,t->x);k=air_pt_slot(q,t->k);
  unsigned lane=(unsigned)p->recipes[0].lane;
  for (unsigned off=0;off<64;off+=16){
    unsigned a=air_pt_load(q,d,off);
    for (unsigned stripe=0;stripe<stripes;++stripe){
      unsigned xv=air_pt_load(q,x,off+64*stripe),kv=air_pt_load(q,k,off+8*stripe);
      a=air_pt_rr(q,AIR_LANE_ADD,a,air_pt_rr(q,lane,xv,kv));
    }
    air_pt_emit(q,(AirValue){.op=AIR_V128_STORE,.type=AIR_U64,.a=air_pt_offset(q,d,off),.b=a});
  }
  air_pt_emit(q,(AirValue){.op=AIR_VSET,.type=AIR_U64,.imm=p->index,.a=air_pt_const(q,8)});
  j=air_pt_slot(q,t->j);
  air_pt_emit(q,(AirValue){.op=AIR_VSET,.type=AIR_U64,.imm=t->j,.a=air_pt_offset(q,j,stripes-1u)});
  q->block[q->nb++]=(AirBlock){.start=start,.end=q->nv,.target=latch,.exit=AIR_JMP};
}
static void air_pt_try(const AirFunction *f,AirFunction *w,const AirVpPlan *p) {
  enum { EXTRA=192 };
  if (!f->is_aot || (!(f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) &&
      !air_function_feature_enabled(f,AIR_OPT_FEATURE_STRIPE_TILE)) ||
      !air_function_pair_tile_enabled(f) ||
      f->nasms || f->npins || f->ncalls ||
      f->nswitches || f->has_setjmp || f->x64_gnu_setjmp || f->is_vararg ||
      f->x64_cfi || f->x64_debug || f->block_counts || f->branch_prob ||
      f->ncir_hazard_certs || p->append_mode || w->nb>AIR_VP_MAX_BLOCKS-2 ||
      w->nv>AIR_MAX_VALUES-EXTRA || !air_valid(f)) return;
  for (unsigned b=0;b<f->nb;++b) if (f->block[b].exit==AIR_JMPI) return;
  AirVpCfg g={0}; AirPairTile t={0};
  if (!air_vp_cfg_build(f,&g)) { air_vp_cfg_dispose(&g); return; }
  int ok=air_pt_match(f,p,&g,&t);
  air_vp_cfg_dispose(&g);
  if(!ok)return;
  /* Ordinary marked O3 uses the hybrid when it fits the narrow shape and
   * growth budget. Legacy/aggressive callers retain two stripes unless
   * explicitly testing a wider version. Each 16-byte destination chunk is
   * independent, addition wraps modulo 64, and the wider guard covers all
   * four stripes. */
  int ordinary = !(f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT);
  int hybrid=(ordinary || getenv("AIR_EXPERIMENT_VPLAN_FOUR_WITH_RESIDUE")!=NULL) &&
             !p->needs_scratch && !getenv("AIR_EXPERIMENT_VPLAN_TWO_STRIPES");
  unsigned blocks=ordinary?6u:5u;
  if (hybrid && (w->nb>AIR_VP_MAX_BLOCKS-blocks || w->nv>AIR_MAX_VALUES-(2*EXTRA+128))) hybrid=0;
  int low_count=hybrid&&ordinary;
  unsigned stripes=(hybrid||getenv("AIR_EXPERIMENT_VPLAN_FOUR_STRIPES")) ? 4u : 2u;
  unsigned delta=w->nb-f->nb;
  unsigned pre=air_cv_shift(p->head,t.pre,delta), latch=air_cv_shift(p->head,t.latch,delta);
  if (w->block[pre].exit!=AIR_JMP || w->block[pre].target!=p->head) return;
  AirFunction q=*w;
  /* Reserve space for the measured fixed body; the policy's independent
   * max_new_values check below still rejects excessive growth. */
  unsigned extra = (hybrid ? 2*EXTRA+128 : stripes==4 ? EXTRA+128 : EXTRA);
  if (w->nv > AIR_MAX_VALUES-extra) return;
  q.vcap=w->nv+extra; q.bcap=w->nb+(hybrid?blocks:2u);
  q.v=malloc(q.vcap*sizeof *q.v);q.block=malloc(q.bcap*sizeof *q.block);
  if(!q.v||!q.block){free(q.v);free(q.block);return;}
  memcpy(q.v,w->v,w->nv*sizeof *q.v);memcpy(q.block,w->block,w->nb*sizeof *q.block);
  unsigned first_guard=q.nb;
  /* The exact matching H condition is j<n and neither slot is written
   * on the preheader edge. Thus remaining=n-j cannot underflow on entry.
   * For a single remaining stripe, avoid evaluating either wide span.
   * A failed four-span check enters the two-range check directly. */
  if (low_count) {
    unsigned start=q.nv,j=air_pt_slot(&q,t.j),n=air_pt_slot(&q,t.n);
    unsigned cnt=air_pt_cmp(&q,AIR_CC_ULT,air_pt_op(&q,AIR_SUB,n,j),air_pt_const(&q,2));
    q.block[q.nb++]=(AirBlock){.start=start,.end=q.nv,.result=cnt,.target=p->head,.exit=AIR_JNZ};
  }
  air_pt_append(&q,&t,p,hybrid?2u:stripes,p->head,latch,low_count);
  q.block[pre].target=first_guard;
  /* Small inputs should not execute a second complete address-range check.
   * For four or more remaining stripes, check the larger spans. If they
   * overlap, retry the valid two-stripe plan, not an unchecked two-stripe path.
   * Both successful bodies rejoin the single original outer latch. */
  unsigned narrow_nb=q.nb,narrow_nv=q.nv;
  if (hybrid && narrow_nv<q.vcap && narrow_nv-f->nv<=p->max_new_values) {
    unsigned route=q.nb,start=q.nv,j=air_pt_slot(&q,t.j),n=air_pt_slot(&q,t.n);
    unsigned cnt=low_count
      ? air_pt_cmp(&q,AIR_CC_ULT,air_pt_op(&q,AIR_SUB,n,j),air_pt_const(&q,4))
      : air_pt_bad_count(&q,j,n,4);
    q.block[q.nb++]=(AirBlock){.start=start,.end=q.nv,.result=cnt,.target=first_guard,.exit=AIR_JNZ};
    air_pt_append(&q,&t,p,4,first_guard+(unsigned)low_count,latch,1);
    q.block[pre].target=route;
    if(q.nv>=q.vcap || q.nv-f->nv>p->max_new_values || q.nv-narrow_nv>224u || !air_valid(&q)){
      q.nb=narrow_nb;q.nv=narrow_nv;q.block[pre].target=first_guard;hybrid=0;stripes=2;
    }
  }
  if(q.nv<q.vcap && q.nv-f->nv<=p->max_new_values && air_valid(&q)){
    free(w->v);free(w->block);*w=q;
    if(air_cv_trace_on())fprintf(stderr,"AIR_CV_PAIR_TILE head=%u outer=%u stripes=%u residue=%u accumulators=4\n",
                                 t.ih,t.h,stripes,hybrid?2u:1u);
  }else{free(q.v);free(q.block);}
}
