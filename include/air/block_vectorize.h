/* AOT loop widening over proved native frame spans. */
#pragma once
#include "block_cfg.h"
#include <limits.h>

enum { AIR_VEC_MAX_BODY = 48, AIR_VEC_MAX_FUNCTION = 4096 };

typedef struct {
  unsigned head, body, preheader, index, width, needs_tail;
  /* The limit is either a loop-invariant slot or the immediate itself. */
  AirValue limit;
  int64_t off[3]; /* destination, lhs, rhs, relative to the frame base */
  AirVecBitOp op;
#if AIR_EXPERIMENTAL_E2K_PACKED
  unsigned arith, alignment; /* Nonzero arith is AirVecArithOp + 1. */
#endif
} AirVecLoop;

static unsigned air_vec_find_set(const AirFunction *f, unsigned block, uint64_t slot) {
  const AirBlock *b=&f->block[block];
  for (unsigned i=b->end; i>b->start;) {
    const AirValue *v=&f->v[--i];
    if (v->op==AIR_VSET && v->imm==slot) return v->a;
  }
  return UINT_MAX;
}

static int air_vec_slot(const AirFunction *f, const AirValue *v, unsigned slot) {
  return v->op==AIR_VGET && v->imm==slot && air_int_width(v->type)==64 &&
         air_int_width(f->vars[slot].type)==64;
}

static int air_vec_imm(const AirValue *v, uint64_t imm) {
  return v->op==AIR_IMM && v->imm==imm && air_int_width(v->type)==64;
}

static const AirValue *air_vec_immediate_operand(const AirFunction *f, const AirValue *v,
                                                unsigned *other) {
  if (f->v[v->b].op==AIR_IMM) {
    *other=v->a;
    return &f->v[v->b];
  }
  *other=v->b;
  return f->v[v->a].op==AIR_IMM ? &f->v[v->a] : NULL;
}

static int air_vec_address(const AirFunction *f, unsigned id, unsigned pre, unsigned index,
                           unsigned width, uint64_t extent, int64_t *offset) {
  const AirValue *addr=&f->v[id];
  if (addr->op!=AIR_ADD || air_int_width(addr->type)!=64) return 0;
  for (unsigned swap=0; swap<2; swap++) {
    unsigned base=swap ? addr->b : addr->a;
    const AirValue *scale=&f->v[swap ? addr->a : addr->b];
    if (width==1) {
      if (!air_vec_slot(f,scale,index)) continue;
    } else {
      if (air_int_width(scale->type)!=64) continue;
      unsigned input;
      const AirValue *imm;
      if (scale->op==AIR_SHL) {
        input=scale->a;
        imm=&f->v[scale->b];
        if (!air_vec_imm(imm,(unsigned)__builtin_ctz(width))) continue;
      } else if (scale->op==AIR_MUL) {
        imm=air_vec_immediate_operand(f,scale,&input);
        if (!imm || !air_vec_imm(imm,width)) continue;
      } else continue;
      if (!air_vec_slot(f,&f->v[input],index)) continue;
    }
    const AirValue *p=&f->v[base];
    if (p->op==AIR_VGET && p->imm!=index && air_int_width(p->type)==64 &&
        air_int_width(f->vars[p->imm].type)==64) {
      base=air_vec_find_set(f,pre,p->imm);
      if (base==UINT_MAX) continue;
      p=&f->v[base];
    }
    if (p->op!=AIR_FRAME_ADDR || air_int_width(p->type)!=64 ||
        p->imm < UINT64_C(0)-(unsigned)f->frame_size || p->imm>UINT64_C(0)-extent)
      continue;
    *offset=-(int64_t)(UINT64_C(0)-p->imm);
    return 1;
  }
  return 0;
}

static int air_vec_match(const AirFunction *f, unsigned head, const uint64_t *pred,
                         AirVecLoop *loop
#if AIR_EXPERIMENTAL_E2K_PACKED
                         , int e2k_arith
#endif
                        ) {
  const AirBlock *h=&f->block[head];
  if (h->exit!=AIR_JNZ || h->target==head+1 || h->end-h->start>8) return 0;
  const AirValue *cmp=&f->v[h->result];
  if (cmp->op!=AIR_ICMP || (cmp->type!=AIR_BOOL && air_int_width(cmp->type)!=64)) return 0;
  unsigned body;
  switch (cmp->aux) {
  case AIR_CC_SLT: case AIR_CC_ULT: body=h->target; break;
  case AIR_CC_SGE: case AIR_CC_UGE: body=head+1; break;
  default: return 0;
  }
  if (!body || body==head || pred[body]!=air_cfg_bit(head) ||
      !(pred[head]&air_cfg_bit(body))) return 0;
  uint64_t pre_set=pred[head]&~air_cfg_bit(body);
  if (!pre_set || (pre_set&(pre_set-1))) return 0;
  unsigned pre=air_cfg_take(&pre_set);
  if (pre==head) return 0;
  const AirBlock *b=&f->block[body];
  if (b->exit!=AIR_JMP || b->target!=head || b->end-b->start>AIR_VEC_MAX_BODY) return 0;
  const AirValue *index=&f->v[cmp->a], *limit=&f->v[cmp->b];
  if (index->op!=AIR_VGET || !air_vec_slot(f,index,(unsigned)index->imm) ||
      air_int_width(limit->type)!=64) return 0;
  const unsigned slot=(unsigned)index->imm;
  for (unsigned i=h->start;i<h->end;i++)
    if (i!=h->result && i!=cmp->a && i!=cmp->b && f->v[i].op!=AIR_NOP) return 0;
  const unsigned init=air_vec_find_set(f,pre,slot);
  if (init==UINT_MAX || !air_vec_imm(&f->v[init],0)) return 0;

  const AirValue *set=NULL, *st=NULL;
  unsigned stores=0, loads=0, store_index=0, set_index=0;
  for (unsigned i=b->start;i<b->end;i++) {
    const AirValue *v=&f->v[i];
    switch (v->op) {
    case AIR_NOP: case AIR_VGET: case AIR_IMM: case AIR_FRAME_ADDR:
    case AIR_ADD: case AIR_MUL: case AIR_SHL: case AIR_AND: case AIR_OR: case AIR_XOR:
      break;
#if AIR_EXPERIMENTAL_E2K_PACKED
    case AIR_SUB: if (e2k_arith) break; return 0;
#endif
    case AIR_LOAD: loads++; break;
    case AIR_STORE: st=v; stores++; store_index=i; break;
    case AIR_VSET: if (set || v->imm!=slot) return 0; set=v; set_index=i; break;
    default: return 0;
    }
  }
  if (!set || !st || stores!=1 || loads!=2 || set_index<=store_index) return 0;
  const AirValue *inc=&f->v[set->a];
  if (inc->op!=AIR_ADD || air_int_width(inc->type)!=64) return 0;
  unsigned prev;
  const AirValue *step=air_vec_immediate_operand(f,inc,&prev);
  if (!step || !air_vec_imm(step,1) || !air_vec_slot(f,&f->v[prev],slot)) return 0;

  uint64_t bound;
  unsigned bounded_by_mask=0;
  if (limit->op==AIR_IMM) bound=limit->imm;
  else if (limit->op==AIR_VGET && limit->imm!=slot &&
           air_int_width(f->vars[limit->imm].type)==64) {
    unsigned id=air_vec_find_set(f,pre,limit->imm);
    if (id==UINT_MAX) return 0;
    const AirValue *value=&f->v[id];
    if (value->op==AIR_IMM && air_int_width(value->type)==64) bound=value->imm;
    else if (value->op==AIR_AND && air_int_width(value->type)==64) {
      unsigned other;
      const AirValue *mask=air_vec_immediate_operand(f,value,&other);
      if (!mask || air_int_width(mask->type)!=64 || air_int_width(f->v[other].type)!=64) return 0;
      bound=mask->imm;
      bounded_by_mask=1;
    } else return 0;
  } else return 0;

  unsigned width=(unsigned)st->aux;
  if (width!=1 && width!=2 && width!=4 && width!=8) return 0;
  if (bound < 16/width || bound > (unsigned)f->frame_size/width) return 0;
  const AirValue *bin=&f->v[st->b];
  AirVecBitOp op = AIR_VEC_AND;
#if AIR_EXPERIMENTAL_E2K_PACKED
  unsigned arith = 0;
  if (e2k_arith) {
    /* A lane consumes exactly the low store width. Truncation commutes
     * with integer +/- modulo 2^width, including signed input extension. */
    if (bin->op != AIR_ADD && bin->op != AIR_SUB) return 0;
    arith = 1u + (unsigned)__builtin_ctz(width) +
            (bin->op == AIR_SUB ? AIR_VEC_SUB8 : AIR_VEC_ADD8);
  } else
#endif
  switch (bin->op) {
  case AIR_AND: op=AIR_VEC_AND; break;
  case AIR_OR: op=AIR_VEC_OR; break;
  case AIR_XOR: op=AIR_VEC_XOR; break;
  default: return 0;
  }
  const AirValue *lhs=&f->v[bin->a], *rhs=&f->v[bin->b];
  if (lhs==rhs || lhs->op!=AIR_LOAD || rhs->op!=AIR_LOAD ||
      ((unsigned)lhs->aux!=width && (unsigned)lhs->aux!=(width|16)) ||
      ((unsigned)rhs->aux!=width && (unsigned)rhs->aux!=(width|16)) ||
      air_int_width(bin->type)<8*width ||
      air_int_width(lhs->type)<8*width || air_int_width(rhs->type)<8*width) return 0;

  uint64_t extent=bound*width;
  int64_t off[3];
  if (!air_vec_address(f,st->a,pre,slot,width,extent,&off[0]) ||
      !air_vec_address(f,lhs->a,pre,slot,width,extent,&off[1]) ||
      !air_vec_address(f,rhs->a,pre,slot,width,extent,&off[2])) return 0;
  for (unsigned i=1;i<3;i++)
    if (off[0]!=off[i] && off[0]<(int64_t)extent+off[i] &&
                         off[i]<(int64_t)extent+off[0]) return 0;
  *loop=(AirVecLoop){head,body,pre,slot,width,
                     bounded_by_mask || bound % (16/width)!=0,*limit,
                     {off[0],off[1],off[2]},op};
#if AIR_EXPERIMENTAL_E2K_PACKED
  loop->arith = arith;
  /* The e2k guest gateway requires 16-byte SP; logical frame placement
   * preserves it. A 16-byte-wide iteration never changes the residue. */
  if (arith && !((off[0] | off[1] | off[2]) & 15)) loop->alignment = 16;
#endif
  return 1;
}

/* A second loop runs the aligned prefix; the old loop remains the scalar
 * remainder with its original comparison and statement order. The proven
 * bounds keep i and limit nonnegative even for source signed comparisons. */
static inline unsigned air_vec_shift_block(unsigned head, unsigned k) {
  return k<head ? k : k+2;
}

static inline unsigned air_vec_emit(AirFunction *w, AirValue v) {
  w->v[w->nv]=v;
  return w->nv++;
}

static void air_vec_emit_chunk(AirFunction *w, const AirVecLoop *p, const AirBlock *b) {
  unsigned i=air_vec_emit(w,(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=p->index,.line=b->line});
  unsigned offset=i;
  if (p->width!=1) {
    unsigned s=air_vec_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=(unsigned)__builtin_ctz(p->width),.line=b->line});
    offset=air_vec_emit(w,(AirValue){.op=AIR_SHL,.type=AIR_U64,.a=i,.b=s,.line=b->line});
  }
  unsigned a[3];
  for (unsigned j=0;j<3;j++) {
    unsigned base=air_vec_emit(w,(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)p->off[j],.line=b->line});
    a[j]=air_vec_emit(w,(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=base,.b=offset,.line=b->line});
  }
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (p->arith)
    air_vec_emit(w,(AirValue){.op=AIR_V128_ARITH_MEM,.type=AIR_U64,.a=a[0],.b=a[1],.c=a[2],
                              .aux=(int)p->arith-1,.imm=p->alignment,.line=b->line});
  else
#endif
    air_vec_emit(w,(AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=a[0],.b=a[1],.c=a[2],.aux=p->op,.line=b->line});
  unsigned n=air_vec_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=16/p->width,.line=b->line});
  unsigned next=air_vec_emit(w,(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=i,.b=n,.line=b->line});
  air_vec_emit(w,(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=next,.imm=p->index,.line=b->line});
}

/* f must be valid; on success w owns v/block only; w borrows all other
 * storage. No changes on miss. Deliberately cap code growth at one loop. */
#if AIR_EXPERIMENTAL_E2K_PACKED
static int air_vec_private_frame(const AirFunction *f) {
  uint8_t address[AIR_VEC_MAX_FUNCTION] = {0};
  /* `f->nv` is bounded by the structural gate. Array bases may be
   * affine expressions. Reject any hidden derivation through an opaque
   * arithmetic op, storing a pointer as data, SSA slot, or exit. */
  for (unsigned k=0;k<f->nb;++k) {
    const AirBlock *b=f->block+k;
    for (unsigned i=b->start;i<b->end;++i) {
      const AirValue *v=f->v+i;
      int n=air_arity(v->op);
      int a=n>=1 && address[v->a], d=n>=2 && address[v->b], c=n==3 && address[v->c];
      if (v->op==AIR_FRAME_ADDR) address[i]=1;
      else if ((v->op==AIR_ADD || v->op==AIR_SUB) && (a || d)) {
        if (air_int_width(v->type)!=64 || (a && d) || (d && v->op==AIR_SUB)) return 0;
        address[i]=1;
      } else if (v->op==AIR_COPY && a) {
        if (air_int_width(v->type)!=64) return 0;
        address[i]=1;
      } else if (v->op==AIR_MEMCPY_SMALL || v->op==AIR_MEMSET_SMALL) {
        address[i]=(uint8_t)a; /* Its result is the destination pointer. */
      } else if ((a && v->op!=AIR_LOAD && v->op!=AIR_STORE && v->op!=AIR_MEMCMP_SMALL) ||
                 (d && v->op!=AIR_MEMCMP_SMALL) || c) return 0;
    }
    if (air_exit_has_value(b->exit) && address[b->result]) return 0;
  }
  return 1;
}

static inline int air_vectorize_frame_copy_policy(const AirFunction *f, AirFunction *w,
                                                   int e2k_arith) {
#else
static inline int air_vectorize_frame_copy(const AirFunction *f, AirFunction *w) {
#endif
  if (f->nb<4 || f->nb>AIR_CFG_MAX_BLOCKS || f->nv>AIR_VEC_MAX_FUNCTION ||
      f->frame_size<16 || f->ncalls || f->nasms || f->npins || f->bc_fail_fn ||
      f->nswitches || f->is_vararg) return 0;
  uint64_t pred[AIR_CFG_MAX_BLOCKS]={0};
  for (unsigned k=0;k<f->nb;k++) {
    uint64_t edges;
    if (!air_cfg_successors(f,k,&edges)) return 0;
    while (edges) pred[air_cfg_take(&edges)]|=air_cfg_bit(k);
  }
  AirVecLoop p;
  unsigned h;
  for (h=1;h<f->nb;h++) if (air_vec_match(f,h,pred,&p
#if AIR_EXPERIMENTAL_E2K_PACKED
                                         , e2k_arith
#endif
                                        )) break;
  if (h==f->nb) return 0;
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (e2k_arith && !air_vec_private_frame(f)) return 0;
#endif
  for (unsigned i=0;i<f->nv;i++)
    switch (f->v[i].op) {
    case AIR_WASM_TRY: case AIR_WASM_LONGJMP: case AIR_WASM_AOT_YIELD:
    case AIR_RAW_ASM: case AIR_BOUNDS_CHECK: case AIR_LADDR:
      return 0;
    default: break;
    }

  *w=*f;
  w->nv=w->nb=0;
  w->vcap=f->nv+24;
  w->bcap=f->nb+(p.needs_tail?2:0);
  w->v=(AirValue *)malloc(w->vcap*sizeof *w->v);
  w->block=(AirBlock *)malloc(w->bcap*sizeof *w->block);
  if (!w->v || !w->block) goto fail;
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    if (p.needs_tail && k==p.head) {
      unsigned start=w->nv;
      unsigned i=air_vec_emit(w,(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=p.index,.line=b->line});
      AirValue fresh={.op=p.limit.op,.type=p.limit.type,.imm=p.limit.imm,.line=b->line};
      unsigned n=air_vec_emit(w,fresh);
      unsigned mask=air_vec_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=~(UINT64_C(16)/p.width-1),.line=b->line});
      unsigned bulk=air_vec_emit(w,(AirValue){.op=AIR_AND,.type=AIR_U64,.a=n,.b=mask,.line=b->line});
      unsigned c=air_vec_emit(w,(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=i,.b=bulk,.aux=AIR_CC_UGE,.line=b->line});
      w->block[w->nb++]=(AirBlock){start,w->nv,c,p.head+2,AIR_JNZ,b->line};
      start=w->nv;
      air_vec_emit_chunk(w,&p,&f->block[p.body]);
      w->block[w->nb++]=(AirBlock){start,w->nv,0,p.head,AIR_JMP,b->line};
    }
    unsigned start=w->nv;
    if (!p.needs_tail && k==p.body) {
      air_vec_emit_chunk(w,&p,b);
      w->block[w->nb++]=(AirBlock){start,w->nv,0,p.head,AIR_JMP,b->line};
      continue; /* With exact divisibility, no guard or scalar code is needed. */
    }
    for (unsigned i=b->start;i<b->end;i++) {
      AirValue v=f->v[i];
      int arity=air_arity(v.op);
      if (arity>=1) v.a=start+(v.a-b->start);
      if (arity>=2) v.b=start+(v.b-b->start);
      if (arity>=3) v.c=start+(v.c-b->start);
      air_vec_emit(w,v);
    }
    AirBlock out=*b;
    out.start=start;
    out.end=w->nv;
    if (air_exit_has_value(out.exit)) out.result=start+(out.result-b->start);
    if (p.needs_tail && (out.exit==AIR_JMP || out.exit==AIR_JNZ) &&
        !(k==p.preheader && out.target==p.head))
      out.target=air_vec_shift_block(p.head,out.target);
    w->block[w->nb++]=out;
  }
  if (air_valid(w)) return 1;
fail:
  free(w->v);
  free(w->block);
  *w=(AirFunction){0};
  return 0;
}

#if AIR_EXPERIMENTAL_E2K_PACKED
static inline int air_vectorize_frame_copy(const AirFunction *f, AirFunction *w) {
  return air_vectorize_frame_copy_policy(f,w,0);
}
#endif
