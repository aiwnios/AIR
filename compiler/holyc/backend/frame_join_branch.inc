#include <stdbool.h>

/* One private native HolyC frame-home proof. No memory operation is edited.
 * Both incoming arms write the whole same aligned, unescaped home. */
static bool holyc_frame_join_prove(const AirFunction *f,bool *truth) {
  enum { LEFT=1, RIGHT=2, JOIN=3, NOT_TAKEN=4, TAKEN=5, DEAD=6 };
  if (!f || !f->block || !f->v || !truth || f->nb!=7 || f->nv>128 || f->frame_size<8 || f->skip_verify || f->is_aot ||
      f->nvars || f->ncalls || f->nasms || f->npins || f->nswitches || f->is_vararg ||
      f->bc_fail_fn || f->has_setjmp || f->x64_gnu_setjmp || f->x64_debug ||
      f->x64_cfi || f->x64_place_raw || f->block_counts || f->branch_prob)
    return false;
  const AirBlock *b=f->block;
  if (b[0].exit!=AIR_JNZ || b[0].target!=RIGHT ||
      b[LEFT].exit!=AIR_JMP || b[LEFT].target!=JOIN || b[RIGHT].exit!=AIR_NEXT ||
      b[JOIN].exit!=AIR_JNZ || b[JOIN].target!=TAKEN || b[NOT_TAKEN].exit!=AIR_RET ||
      b[TAKEN].exit!=AIR_RET || b[DEAD].exit!=AIR_RET || !air_valid(f))
    return false;
  const AirValue *cmp=&f->v[b[JOIN].result];
  if (cmp->op!=AIR_ICMP || cmp->type!=AIR_I64 ||
      (cmp->aux!=AIR_CC_EQ && cmp->aux!=AIR_CC_NE))
    return false;
  unsigned read=cmp->a,key=cmp->b;
  if (f->v[read].op==AIR_IMM) { unsigned t=read; read=key; key=t; }
  const AirValue *load=&f->v[read], *imm=&f->v[key];
  if (load->op!=AIR_LOAD || imm->op!=AIR_IMM || load->type!=AIR_I64 ||
      imm->type!=AIR_I64 || f->v[load->a].op!=AIR_FRAME_ADDR)
    return false;
  int64_t home=(int64_t)f->v[load->a].imm;
  if (home>=0 || home<-(int64_t)f->frame_size || (home&7)) return false;
  unsigned vals[2]={0,0};
  for (unsigned k=0;k<f->nb;k++) {
    for (unsigned i=b[k].start;i<b[k].end;i++) {
      const AirValue *v=&f->v[i];
      if (v->debug_location) return false;
      switch (v->op) {
      case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_FRAME_ADDR:
      case AIR_COPY: case AIR_ICMP: case AIR_OR: case AIR_ADD:
      case AIR_LOAD: case AIR_STORE: break;
      default: return false;
      }
      bool mem=v->op==AIR_LOAD || v->op==AIR_STORE;
      int arity=air_arity(v->op);
      const unsigned args[]={v->a,v->b,v->c};
      for (int n=0;n<arity;n++)
        if (f->v[args[n]].op==AIR_FRAME_ADDR && (n || !mem)) return false;
      if (!mem) continue;
      const AirValue *address=&f->v[v->a];
      int64_t offset=(int64_t)address->imm;
      /* Full-width aligned direct frame accesses cannot partially overlap;
       * incoming ABI homes are separate from negative local homes. */
      if (address->op!=AIR_FRAME_ADDR || address->aux || (offset&7) ||
          ((offset<0) ? (offset<-(int64_t)f->frame_size) :
                        (offset<16 || offset>f->neg_span)) ||
          v->type!=AIR_I64 ||
          (v->op==AIR_LOAD ? (v->aux!=8 && v->aux!=24) : v->aux!=8))
        return false;
      if (offset!=home || v->op!=AIR_STORE) continue;
      if ((k!=LEFT && k!=RIGHT) || vals[k-1]) return false;
      vals[k-1]=v->b+1u;
    }
    if (air_exit_has_value(b[k].exit) && f->v[b[k].result].op==AIR_FRAME_ADDR)
      return false;
  }
  bool branch=false;
  for (unsigned arm=0;arm<2;arm++) {
    if (!vals[arm]) return false;
    const AirValue *x=&f->v[vals[arm]-1];
    if (x->type!=AIR_I64) return false;
    bool equal;
    if (x->op==AIR_IMM) equal=x->imm==imm->imm;
    else if (x->op==AIR_OR) {
      const AirValue *a=&f->v[x->a], *m=&f->v[x->b];
      if (a->op==AIR_IMM) { const AirValue *t=a; a=m; m=t; }
      if (a->type!=AIR_I64 || m->op!=AIR_IMM || m->type!=AIR_I64 ||
          !(m->imm&~imm->imm)) return false;
      equal=false;
    } else return false;
    bool q=cmp->aux==AIR_CC_EQ?equal:!equal;
    if (arm && q!=branch) return false;
    branch=q;
  }
  *truth=branch;
  return true;
}

static bool holyc_frame_join_fold(AirFunction *f, AirAllocation *a) {
  bool truth;
  if (!f || !a || !a->last || a->cap<f->nv || !holyc_frame_join_prove(f,&truth)) return false;
  AirBlock *b=&f->block[3];
  b->exit=truth?AIR_JMP:AIR_NEXT;
  b->target=truth?b->target:0;
  b->result=0;
  air_liveness_block(f,a,b);
  return true;
}
