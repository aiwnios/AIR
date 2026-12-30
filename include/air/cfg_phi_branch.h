/* One CFG consumer of the complete edge-bound operand proof. */
#pragma once
#include "cfg_phi_operands.h"

typedef struct {
  unsigned head, result, read, bound, taken;
} AirCfgPhiTest;

typedef struct {
  AirCfgPhiOperands operands;
  AirCfgPhiTest test;
  uint64_t literal;
  AirCc cc;
  bool truth;
} AirCfgPhiBranch;

/* Word EQ/NE of a join read and one typed literal. Match no casts,
 * relations, loads or noncanonical conditions. */
static inline bool air_cfg_match_phi_test(const AirFunction *f,unsigned head,
                                             AirCfgPhiTest *out) {
  if (!f || !f->block || !f->v || !head || head>=f->nb || head+1>=f->nb)
    return false;
  const AirBlock *b=&f->block[head];
  unsigned result=b->result;
  if (b->exit!=AIR_JNZ || b->target>=f->nb || b->target==air_jnz_false(b,head) ||
      result<b->start || result>=b->end || result>=f->nv)
    return false;
  const AirValue *cmp=&f->v[result];
  if (cmp->op!=AIR_ICMP || (cmp->aux!=AIR_CC_EQ && cmp->aux!=AIR_CC_NE) ||
      !air_cfg_transfer_type(cmp->type) || cmp->a<b->start || cmp->b<b->start ||
      cmp->a>=result || cmp->b>=result)
    return false;
  unsigned read=cmp->a,bound=cmp->b;
  if (f->v[read].op==AIR_IMM) { unsigned swap=read; read=bound; bound=swap; }
  const AirValue *r=&f->v[read], *k=&f->v[bound];
  if (r->op!=AIR_VGET || k->op!=AIR_IMM || r->type!=k->type ||
      air_int_width(r->type)<32)
    return false;
  *out=(AirCfgPhiTest){head,result,read,bound,b->target};
  return true;
}

static inline bool air_cfg_phi_loop_branch_safe(const AirFunction *f,
                                                 const AirCfgPhiTest *t,
                                                 const AirCfgPhiOperands *p,
                                                 bool truth) {
  uint64_t loop=p->loop_members;
  unsigned yes=t->taken, no=t->head+1;
  /* Fold only a real loop-side condition whose surviving edge stays in
   * the loop; a removed exit, not an arbitrary change to loop topology. */
  if (!loop || !(loop&air_cfg_bit(truth?yes:no)) || (loop&air_cfg_bit(truth?no:yes)))
    return false;
  for (unsigned k=0;k<f->nb;k++) {
    if (loop&air_cfg_bit(k)) continue;
    const AirBlock *b=&f->block[k];
    for (unsigned i=b->start;i<b->end;i++)
      if (f->v[i].op==AIR_VGET && f->v[i].imm==p->slot) return false;
  }
  return true;
}

/* Precondition: incoming rows and test were established synchronously on
 * untouched f. Only a literal or a direct argument OR literal qualifies.
 * In the latter case the OR's forced bits rule out equality; they cannot
 * prove equality. In particular a volatile result is not an AIR_ARG. */
static inline bool air_cfg_prove_phi_outcomes(const AirFunction *f,const AirCfgPhiTest *t,
                                                const AirCfgPhiOperands *p,AirCfgPhiBranch *out) {
  if (p->owner!=f || p->join!=t->head || p->read!=t->read || p->count<2 || p->count>AIR_CFG_MAX_BLOCKS)
    return false;
  uint64_t mask_w=air_int_width(p->type)==32?UINT32_MAX:UINT64_MAX;
  uint64_t key=f->v[t->bound].imm&mask_w;
  AirCc cc=f->v[t->result].aux;
  bool truth=false;
  for (unsigned i=0;i<p->count;i++) {
    const AirValue *v=&f->v[p->operands[i].value];
    bool equal;
    if (v->op==AIR_IMM) equal=(v->imm&mask_w)==key;
    else if (v->op==AIR_OR) {
      const AirValue *x=&f->v[v->a], *mask=&f->v[v->b];
      if (x->op==AIR_IMM) { const AirValue *swap=x; x=mask; mask=swap; }
      if (x->op!=AIR_ARG || mask->op!=AIR_IMM || x->type!=p->type ||
          mask->type!=p->type || !((mask->imm&mask_w)&~key))
        return false;
      equal=false;
    } else return false;
    bool q=cc==AIR_CC_EQ?equal:!equal;
    if (i && truth!=q) return false;
    truth=q;
  }
  if (p->cyclic_graph && !air_cfg_phi_loop_branch_safe(f,t,p,truth)) return false;
  *out=(AirCfgPhiBranch){.operands=*p,.test=*t,.literal=key,.cc=cc,.truth=truth};
  return true;
}

static inline bool air_cfg_commit_phi_branch(AirFunction *f,AirAllocation *a,
                                               const AirCfgPhiBranch *old) {
  AirCfgPhiTest t;
  AirCfgPhiOperands p;
  AirCfgPhiBranch now;
  if (!old || old->operands.owner!=f || !f || !a || !a->last || a->cap<f->nv ||
      !air_cfg_match_phi_test(f,old->test.head,&t) ||
      old->test.result!=t.result || old->test.read!=t.read || old->test.bound!=t.bound ||
      old->test.taken!=t.taken ||
      !air_cfg_query_phi_operands_for_branch(f,t.head,t.read,&p) ||
      !air_cfg_same_phi_operands(&p,&old->operands) ||
      !air_cfg_prove_phi_outcomes(f,&t,&p,&now) ||
      old->literal!=now.literal || old->cc!=now.cc || old->truth!=now.truth)
    return false;
  AirBlock *b=&f->block[t.head];
  unsigned dst = now.truth ? t.taken : air_jnz_false(b, t.head);
  b->exit = (dst == t.head + 1) ? AIR_NEXT : AIR_JMP;
  b->target = (b->exit == AIR_NEXT) ? 0 : dst;
  b->result=0;
  air_block_clear_jnz_false(b);
  air_liveness_block(f,a,b);
  return true;
}

#define AIR_REWRITE_CFG_PHI_BRANCH 1
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
#undef AIR_REWRITE_CFG_PHI_BRANCH
