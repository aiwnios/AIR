/* One private signed-I64 value in an indexed, single-entry tested loop.
 * This is a checked in-memory projection, not a CIR serialization or a
 * generic loop optimizer. Producers independently prove scalar/no-alias form. */
#pragma once
#include "air/ir.h"

#ifndef AIR_EXPERIMENTAL_SHARED_CIR_LOOP
#define AIR_EXPERIMENTAL_SHARED_CIR_LOOP 0
#endif

enum { AIR_CIR_LOOP_PRE, AIR_CIR_LOOP_TEST, AIR_CIR_LOOP_BODY, AIR_CIR_LOOP_OUT,
       AIR_CIR_LOOP_PARTS, AIR_CIR_LOOP_MAX_READS = 12 };
#define AIR_CIR_LOOP_NONE UINT32_MAX

typedef struct {
  uint32_t first,last;
  uint8_t nsucc, succ[2]; /* logical roles, not source or AIR layout order */
} AirCirLoopPart;

typedef struct {
  uint32_t position, value, definition;
  uint8_t part;
} AirCirLoopSite;

typedef struct {
  AirCirLoopPart part[AIR_CIR_LOOP_PARTS];
  AirCirLoopSite write[2], read[AIR_CIR_LOOP_MAX_READS];
  uint32_t home;
  uint8_t nread, ready;
} AirCirLoopSlot;

static inline int air_cir_loop_finish(AirCirLoopSlot *p) {
  if (!p || p->ready || !p->home || p->nread<3 || p->nread>AIR_CIR_LOOP_MAX_READS) return 0;
  const AirCirLoopPart *q=p->part;
  if (q[AIR_CIR_LOOP_PRE].nsucc!=1 || q[AIR_CIR_LOOP_PRE].succ[0]!=AIR_CIR_LOOP_TEST ||
      q[AIR_CIR_LOOP_BODY].nsucc!=1 || q[AIR_CIR_LOOP_BODY].succ[0]!=AIR_CIR_LOOP_TEST ||
      q[AIR_CIR_LOOP_OUT].nsucc || q[AIR_CIR_LOOP_TEST].nsucc!=2) return 0;
  unsigned a=q[AIR_CIR_LOOP_TEST].succ[0], b=q[AIR_CIR_LOOP_TEST].succ[1];
  if (!((a==AIR_CIR_LOOP_BODY&&b==AIR_CIR_LOOP_OUT)||(b==AIR_CIR_LOOP_BODY&&a==AIR_CIR_LOOP_OUT)))
    return 0;
  for (unsigned i=0;i<AIR_CIR_LOOP_PARTS;i++) {
    if (!q[i].first || q[i].first>q[i].last) return 0;
    for (unsigned j=0;j<i;j++)
      if (q[i].first<=q[j].last && q[j].first<=q[i].last) return 0;
  }
  for (unsigned n=0;n<2;n++) {
    AirCirLoopSite s=p->write[n]; unsigned part=n?AIR_CIR_LOOP_BODY:AIR_CIR_LOOP_PRE;
    if (s.part!=part || !s.value || s.definition<q[part].first ||
        s.definition>=s.position || s.position>q[part].last) return 0;
  }
  unsigned seen=0;
  for (unsigned n=0;n<p->nread;n++) {
    AirCirLoopSite s=p->read[n]; unsigned part=s.part;
    if (!part || part>=AIR_CIR_LOOP_PARTS || !s.value || s.definition!=s.position ||
        s.position<q[part].first || s.position>q[part].last ||
        (part==AIR_CIR_LOOP_BODY&&s.position>=p->write[1].position)) return 0;
    for (unsigned j=0;j<n;j++)
      if (p->read[j].position==s.position || p->read[j].value==s.value) return 0;
    seen|=1u<<part;
  }
  if (seen!=14) return 0;
  p->ready=1;
  return 1;
}

static inline int air_cir_loop_site(const AirCirLoopSlot *p, int store, uint32_t home,
                                    uint32_t pos, uint32_t value) {
  if (!p || p->ready!=1 || p->nread>AIR_CIR_LOOP_MAX_READS || home!=p->home || !pos || !value) return -1;
  const AirCirLoopSite *s=store?p->write:p->read;
  for (unsigned i=0;i<(store?2u:p->nread);i++)
    if (s[i].position==pos && s[i].value==value) return (int)i;
  return -1;
}

typedef struct {
  uint32_t block[AIR_CIR_LOOP_PARTS], get[AIR_CIR_LOOP_MAX_READS], set[2], slot;
  uint16_t get_seen;
  uint8_t set_seen, added, failed;
} AirCirLoopBindings;

static inline void air_cir_loop_bind_begin(AirCirLoopBindings *b, unsigned slot) {
  *b=(AirCirLoopBindings){.slot=slot};
  for (unsigned i=0;i<AIR_CIR_LOOP_PARTS;i++) b->block[i]=AIR_CIR_LOOP_NONE;
}

static inline void air_cir_loop_bind_site(AirCirLoopBindings *b,const AirCirLoopSlot *p,
                                         int store,unsigned i,unsigned bb,unsigned v,int fresh) {
  if (store?i>=2:(i>=p->nread||i>=AIR_CIR_LOOP_MAX_READS)) { b->failed=1; return; }
  unsigned role=(store?p->write[i]:p->read[i]).part;
  if (role>=AIR_CIR_LOOP_PARTS) { b->failed=1; return; }
  unsigned bit=1u<<i;
  if ((b->block[role]!=AIR_CIR_LOOP_NONE && b->block[role]!=bb) ||
      (store?(b->set_seen&bit):(b->get_seen&bit))) { b->failed=1; return; }
  b->block[role]=bb;
  if (store) {
    b->set_seen|=(uint8_t)bit; b->set[i]=v;
    if (fresh) b->added|=(uint8_t)bit;
  } else {
    b->get_seen|=(uint16_t)bit; b->get[i]=v;
  }
}

static inline int air_cir_loop_jump(const AirBlock *a,unsigned n,unsigned target) {
  return (a->exit==AIR_JMP&&a->target==target)||(a->exit==AIR_NEXT&&n+1==target);
}

/* A header can be lowered before its backedge. Never expose a new slot read
 * until the two exact definitions AND all read sites have actually bound.
 * Keep the original frame stores; discard provisional VSETs on late failure. */
static inline int air_cir_loop_publish(AirFunction *f,const AirCirLoopSlot *p,
                                       const AirCirLoopBindings *b) {
  if (p->ready!=1 || p->nread<3 || p->nread>AIR_CIR_LOOP_MAX_READS || b->failed || b->set_seen!=3 || b->get_seen!=((1u<<p->nread)-1u) ||
      b->slot>=f->nvars || f->vars[b->slot].type!=AIR_I64) goto decline;
  const uint32_t pre=b->block[AIR_CIR_LOOP_PRE], test=b->block[AIR_CIR_LOOP_TEST],
    body=b->block[AIR_CIR_LOOP_BODY], out=b->block[AIR_CIR_LOOP_OUT];
  if (pre || test>=f->nb || body>=f->nb || out>=f->nb || !test || !body || !out ||
      test==body || test==out || body==out) goto decline;
  const AirBlock *h=&f->block[test];
  unsigned h_ft=h->exit==AIR_JNZ?air_jnz_false(h,test):UINT32_MAX;
  if (!air_cir_loop_jump(&f->block[pre],pre,test) || !air_cir_loop_jump(&f->block[body],body,test) ||
      h->exit!=AIR_JNZ || !((h->target==body&&h_ft==out)||(h->target==out&&h_ft==body)) ||
      f->block[out].exit!=AIR_RET) goto decline;
  for (unsigned i=0;i<2;i++) {
    const AirBlock *q=&f->block[b->block[p->write[i].part]]; unsigned v=b->set[i];
    if (v<q->start || v>=q->end || v>=f->nv || f->v[v].op!=AIR_VSET ||
        f->v[v].type!=AIR_I64 || f->v[v].imm!=b->slot || f->v[v].a<q->start ||
        f->v[v].a>=v) goto decline;
  }
  for (unsigned i=0;i<p->nread;i++) {
    const AirBlock *q=&f->block[b->block[p->read[i].part]]; unsigned v=b->get[i];
    if (v<q->start || v>=q->end || v>=f->nv || f->v[v].type!=AIR_I64 ||
        (f->v[v].op!=AIR_LOAD && !(f->v[v].op==AIR_VGET&&f->v[v].imm==b->slot)) ||
        (f->v[v].op==AIR_LOAD && f->v[v].aux!=8 && f->v[v].aux!=24) ||
        (p->read[i].part==AIR_CIR_LOOP_BODY && v>=b->set[1])) goto decline;
    for (unsigned j=0;j<i;j++) if (b->get[j]==v) goto decline;
  }
  for (unsigned i=0;i<p->nread;i++) {
    AirValue *v=&f->v[b->get[i]];
    if (v->op==AIR_VGET) continue; /* C23 may already own the exact virtual home. */
    v->op=AIR_VGET; v->a=v->b=v->c=0; v->aux=0; v->imm=b->slot;
    ++f->vars[b->slot].uses;
  }
  return 1;
decline:
  for (unsigned n=0;n<2;n++) if ((b->added&(1u<<n)) && b->set[n]<f->nv) {
    AirValue *v=&f->v[b->set[n]];
    if (v->op!=AIR_VSET || v->imm!=b->slot) continue;
    *v=(AirValue){.op=AIR_NOP,.line=v->line,.debug_location=v->debug_location};
    if (b->slot<f->nvars && f->vars[b->slot].uses) --f->vars[b->slot].uses;
  }
  return 0;
}
