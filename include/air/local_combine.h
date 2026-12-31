/* Included by block_ir.h. Bounded integer identities inspired by
 * GCC's match.pd. No CFG queries, extra allocation, or fixpoint sweep. */
#pragma once

#include "rule_stats.h"

/* Keep an extension over a mask that already keeps its low bytes. */
#ifndef AIR_COMBINE_EXT_MASK
#define AIR_COMBINE_EXT_MASK 1
#endif

typedef struct {
  int *user;
  unsigned start, end;
  int ready;
  int certified_labels; /* validated once by the optimizer, not a public flag */
} AirLocalUses;

static inline int air_local_can_combine(const AirFunction *f,const AirLocalUses *u) {
  return air_can_schedule(f) || (u && u->certified_labels);
}

static void air_local_note_use(AirLocalUses *u, unsigned id, unsigned at) {
  int *owner=&u->user[id];
  if (*owner==-1) *owner=(int)at;
  else if (*owner!=(int)at) *owner=-2;
}

static void air_local_init_uses(AirLocalUses *u, const AirFunction *f,
                                const AirBlock *b) {
  for (unsigned j=u->start;j<u->end;j++) u->user[j]=-1;
  for (unsigned j=u->start;j<u->end;j++) {
    const AirValue *v=&f->v[j];
    int n=air_arity(v->op);
    if (n>=1) air_local_note_use(u,v->a,j);
    if (n>=2) air_local_note_use(u,v->b,j);
    if (n==3) air_local_note_use(u,v->c,j);
    if (v->op==AIR_CALL) {
      const AirCall *call=&f->calls[v->aux];
      if (!call->is_short) air_local_note_use(u,v->a,j);
      for (unsigned k=0;k<call->nargs;k++)
        air_local_note_use(u,f->call_args[call->arg_start+k].val,j);
      if (call->has_vargc_val) air_local_note_use(u,call->vargc_val,j);
    }
  }
  if (air_exit_has_value(b->exit))
    air_local_note_use(u,b->result,b->end);
  u->ready=1;
}

static int air_local_only_user(AirLocalUses *u, const AirFunction *f,
                                const AirBlock *b, unsigned def, unsigned user) {
  if (!u->ready) air_local_init_uses(u,f,b);
  return u->user[def]==(int)user;
}

/* Ownership is conservatively invalidated when a rewrite exposes a new
 * operand. Stale old edges can inhibit a rewrite but cannot authorize one. */
static void air_local_new_use(AirLocalUses *u, unsigned id) {
  if (u->ready) u->user[id]=-2;
}

/* Shared immediates can still be strength-reduced when every use in the
 * function is the same rewriteable operation with the immediate as its
 * right operand: then the literal can be replaced once for all of them.
 * Scans all blocks because an IMM defined here may be used later. */
static int air_local_imm_users_are(const AirFunction *f, unsigned imm,
                                   AirOp op, AirType type) {
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    for (unsigned j=b->start;j<b->end;j++) {
      const AirValue *v=&f->v[j];
      int n=air_arity(v->op);
      /* A repeated operand counts as both a divisor and a dividend.
       * Rewriting the divisor's payload must never change a dividend. */
      if (n>=1 && v->a==imm) return 0;
      if (n>=2 && v->b==imm && !(v->op==op && v->type==type && v->b==imm)) return 0;
      if (n==3 && v->c==imm) return 0;
      if (v->op==AIR_CALL) {
        const AirCall *call=&f->calls[v->aux];
        if (!call->is_short && v->a==imm) return 0;
        for (unsigned q=0;q<call->nargs;q++)
          if (f->call_args[call->arg_start+q].val==imm) return 0;
        if (call->has_vargc_val && call->vargc_val==imm) return 0;
      }
    }
    if (air_exit_has_value(b->exit) && b->result==imm) return 0;
  }
  return 1;
}

/* Rewrite every user of a shared IMM after its payload was replaced. */
static void air_local_rewrite_imm_users(AirFunction *f, unsigned imm, AirOp from,
                                        AirOp to) {
  for (unsigned k=0;k<f->nb;k++) {
    AirBlock *b=&f->block[k];
    for (unsigned j=b->start;j<b->end;j++) {
      AirValue *v=&f->v[j];
      if (v->op==from && v->b==imm) { v->op=to; v->flags=0; }
    }
  }
}

static unsigned air_local_other(const AirValue *v, unsigned id, int commutes) {
  if (v->b==id) return v->a;
  if (commutes && v->a==id) return v->b;
  return UINT32_MAX;
}

static void air_local_imm(AirValue *v, uint64_t bits) {
  v->op=AIR_IMM;
  v->imm=bits;
  v->flags=0;
  /* A folded number is not the symbol identity the old value may have had. */
  v->symbol_kind=AIR_SYMBOL_NONE;
  v->symbol_id=0;
}

typedef struct { uint64_t zero, one; } AirLocalBits;

/* Keep the record interface at the query boundary, not at every recursive
 * edge. Return the known-zero word and write the known-one word. Below,
 * az/ao denote the zero/one masks for operand a, and likewise for b/c. */
static uint64_t air_local_bits_masks(const AirFunction *f, const AirValue *v,
                                     int depth, uint64_t *known_one) {
  uint64_t zero=0,one=0;
  bool is32;
again:
  if (air_is_float_type(v->type)) goto done;
  is32=v->type==AIR_I32||v->type==AIR_U32;
  if (v->op==AIR_IMM) {
    uint64_t im=is32?(v->imm&UINT32_MAX):v->imm;
    zero=~im;one=im;goto done;
  }
  if (air_is_boolean(v)) {zero=~UINT64_C(1);goto done;}
  if (v->op==AIR_ZEXT ||
      (v->op==AIR_LOAD && !(v->aux&~15))) {
    unsigned width=(unsigned)v->aux;
    if (width==1 || width==2 || width==4)
      zero=UINT64_MAX<<(width*8);
    goto done;
  }
  if (depth<=0 || (!is32 && v->type!=AIR_I64 && v->type!=AIR_U64)) goto done;
  switch(v->op){
  case AIR_COPY: {
    AirType at=f->v[v->a].type;
    if (!is32 && (at==AIR_I64 || at==AIR_U64)) {
      /* Identity transfer. Charge the original depth step even for a
       * self-copy; this query never assumes acyclicity to terminate. */
      v=&f->v[v->a]; --depth; goto again;
    }
    uint64_t ao,az=air_local_bits_masks(f,&f->v[v->a],depth-1,&ao);
    if (is32 || at==AIR_U32) {
      zero=az|(UINT64_MAX<<32);
      one=ao&UINT32_MAX;
    } else if (at==AIR_I32) {
      zero=az&UINT32_MAX;
      one=ao&UINT32_MAX;
      if ((az>>31)&1u) zero|=UINT64_MAX<<32;
      else if ((ao>>31)&1u) one|=UINT64_MAX<<32;
    }
    goto done;
  }
  case AIR_AND: case AIR_OR: case AIR_XOR: {
    uint64_t ao,az=air_local_bits_masks(f,&f->v[v->a],depth-1,&ao);
    uint64_t mask=is32?UINT32_MAX:UINT64_MAX;
    /* AND zero and OR all-ones absorb any second operand. For XOR,
     * no known bits on the left means none can be learned on the right.
     * Apply the usual zero-padding of 32-bit results in each case. */
    if (v->op==AIR_AND && (az&mask)==mask) { zero=UINT64_MAX; break; }
    if (v->op==AIR_OR && (ao&mask)==mask) { zero=~mask; one=mask; break; }
    if (v->op==AIR_XOR && !((az|ao)&mask)) { zero=~mask; break; }
    uint64_t bo,bz=air_local_bits_masks(f,&f->v[v->b],depth-1,&bo);
    if (v->op==AIR_AND) {
      zero=az|bz;
      one=ao&bo;
    } else if (v->op==AIR_OR) {
      zero=az&bz;
      one=ao|bo;
    } else {
      zero=(az&bz)|(ao&bo);
      one=(az&bo)|(ao&bz);
    }
    if (is32) { zero|=UINT64_MAX<<32; one&=UINT32_MAX; }
    break;
  }
  case AIR_SHR: case AIR_SHL: {
    if(f->v[v->b].op!=AIR_IMM)break;
    unsigned sh=(unsigned)(f->v[v->b].imm&(is32?31u:63u));
    uint64_t ao,az=air_local_bits_masks(f,&f->v[v->a],depth-1,&ao);
    if (is32) { az|=UINT64_MAX<<32; ao&=UINT32_MAX; }
    if (v->op==AIR_SHR) {
      uint64_t top=sh?(UINT64_MAX<<(64-sh)):0;
      zero=top|(az>>sh);
      one=ao>>sh;
    } else {
      uint64_t low=sh?((UINT64_C(1)<<sh)-1):0;
      zero=low|(az<<sh);
      one=ao<<sh;
    }
    if (is32) { zero|=UINT64_MAX<<32; one&=UINT32_MAX; }
    break;
  }
  case AIR_SELECT: {
    uint64_t bo,bz=air_local_bits_masks(f,&f->v[v->b],depth-1,&bo);
    uint64_t mask=is32?UINT32_MAX:UINT64_MAX;
    /* A select keeps only facts shared by both arms. */
    if (!((bz|bo)&mask)) { zero=~mask; break; }
    uint64_t co,cz=air_local_bits_masks(f,&f->v[v->c],depth-1,&co);
    zero=bz&cz;
    one=bo&co;
    if (is32) { zero|=UINT64_MAX<<32; one&=UINT32_MAX; }
    break;
  }
  case AIR_SEXT: {
    if(v->aux!=1&&v->aux!=2&&v->aux!=4)break;
    /* The upper bits repeat the sign bit: they are known zero when it is
     * known zero and known one when it is known one. */
    uint64_t ao,az=air_local_bits_masks(f,&f->v[v->a],depth-1,&ao);
    unsigned sign=(unsigned)v->aux*8u-1u;
    uint64_t low=sign==63?UINT64_MAX:((UINT64_C(1)<<(sign+1))-1);
    zero=az&low;
    one=ao&low;
    if ((az>>sign)&1u) zero|=~low;
    else if ((ao>>sign)&1u) one|=~low;
    if (is32) { zero|=UINT64_MAX<<32; one&=UINT32_MAX; }
  }
  default: break;
  }
done:
  *known_one=one;
  return zero;
}

static AirLocalBits air_local_bits_depth(const AirFunction *f, const AirValue *v,
                                         int depth) {
  AirLocalBits k;
  k.zero=air_local_bits_masks(f,v,depth,&k.one);
  return k;
}

static AirLocalBits air_local_bits(const AirFunction *f, const AirValue *v) {
  return air_local_bits_depth(f,v,4);
}

/* x*a (+/-) x*b -> x*(a (+/-) b) in the ring modulo 2^width.
 * Match the same evaluated value ID, not equal source expressions. Both
 * products must become dead. Reuse the LATER input row so late operands
 * dominate their new use; don't move, retry, or remove operand evaluations.
 * Narrow legalization interposes SEXT/ZEXT on each product. Look past
 * those only when the root feeds a single final extension of no more bits.
 * That outer extension still supplies the exact signed/unsigned result.
 * This rule excludes literal, checked, high-half, and floating products. */
static inline int air_local_factor_products(AirFunction *f, const AirBlock *blk,
                                            AirLocalUses *uses, unsigned i,
                                            unsigned observed_bytes, unsigned observer) {
  AirValue *v=&f->v[i];
  unsigned l=v->a, r=v->b, lp=l, rp=r;
  if (l==r || l<blk->start || r<blk->start || l>=i || r>=i || v->aux) return 0;
  if (observed_bytes) {
    const AirValue *le=&f->v[l], *re=&f->v[r];
    if ((le->op!=AIR_ZEXT && le->op!=AIR_SEXT) ||
        (re->op!=AIR_ZEXT && re->op!=AIR_SEXT) ||
        le->type!=v->type || re->type!=v->type ||
        (le->aux!=1 && le->aux!=2 && le->aux!=4) ||
        (re->aux!=1 && re->aux!=2 && re->aux!=4) ||
        (unsigned)le->aux<observed_bytes || (unsigned)re->aux<observed_bytes) return 0;
    lp=le->a; rp=re->a;
  }
  /* Avoid stretching live ranges through long unrelated computations. */
  if (lp==rp || lp<blk->start || rp<blk->start || lp>=i || rp>=i ||
      i-(lp<rp?lp:rp)>16u) return 0;
  const AirValue *p=&f->v[lp], *q=&f->v[rp];
  if (p->op!=AIR_MUL || q->op!=AIR_MUL || p->aux || q->aux ||
      p->type!=v->type || q->type!=v->type) return 0;
  unsigned x, a, b;
  if (p->a==q->a)      { x=p->a; a=p->b; b=q->b; }
  else if (p->a==q->b) { x=p->a; a=p->b; b=q->a; }
  else if (p->b==q->a) { x=p->b; a=p->a; b=q->b; }
  else if (p->b==q->b) { x=p->b; a=p->a; b=q->a; }
  else return 0;
  if (a==b || f->v[x].type!=v->type || f->v[a].type!=v->type ||
      f->v[b].type!=v->type || f->v[x].op==AIR_IMM ||
      f->v[a].op==AIR_IMM || f->v[b].op==AIR_IMM ||
      !air_local_only_user(uses,f,blk,l,i) || !air_local_only_user(uses,f,blk,r,i) ||
      (observed_bytes && (!air_local_only_user(uses,f,blk,i,observer) ||
                          !air_local_only_user(uses,f,blk,lp,l) ||
                          !air_local_only_user(uses,f,blk,rp,r)))) return 0;
  unsigned sum=l>r?l:r;
  if (x>=i || a>=sum || b>=sum) return 0;
  f->v[sum]=(AirValue){.op=v->op,.type=v->type,.a=a,.b=b,
                        .line=v->line,.debug_location=v->debug_location};
  v->op=AIR_MUL; v->a=x; v->b=sum; v->flags=0;
  air_local_new_use(uses,x); air_local_new_use(uses,a); air_local_new_use(uses,b);
  return 1;
}

/* Saturating upper bound for a nonnegative signed-32 candidate. Use
 * only full-width modular ADD/MUL whose two recursively bounded operands
 * cannot overflow even unsigned 64-bit arithmetic. Any unknown, negative,
 * wrapped or too-large result returns the sentinel; no source UB assumption. */
static uint64_t air_local_s32_ceiling(const AirFunction *f, const AirValue *v,
                                     unsigned depth) {
  const uint64_t limit = UINT64_C(1) << 31;
  if (air_int_width(v->type) < 32) return limit;
  if (depth && v->op == AIR_COPY)
    return air_local_s32_ceiling(f, &f->v[v->a], depth - 1);
  uint64_t ceiling;
  if (depth && (v->op == AIR_ADD || v->op == AIR_MUL)) {
    uint64_t a = air_local_s32_ceiling(f, &f->v[v->a], depth - 1);
    if (a == limit) return limit;
    uint64_t b = air_local_s32_ceiling(f, &f->v[v->b], depth - 1);
    if (b == limit) return limit;
    ceiling = v->op == AIR_ADD ? a + b : a * b;
  } else {
    ceiling = ~air_local_bits_depth(f, v, 2).zero;
  }
  return ceiling < limit ? ceiling : limit;
}

/* A same-width integer load followed by a sign/zero extension can
 * perform that extension at the load. Never change the access size or
 * position (a wider read can touch a different page). For an unsigned
 * load followed by a wider extension, or a boolean, no work is needed.
 * Mutate a producer only with a unique consumer, and discard cached
 * reload facts referring to its old representation. */
static inline unsigned air_local_extend(AirFunction *f, const AirBlock *b,
                                        AirLocalUses *uses, AirReloadCache *cache,
                                        unsigned i) {
  AirValue *ext=&f->v[i], *v=&f->v[ext->a];
  if (air_int_width(ext->type)!=64 || air_is_float_type(v->type)) return i;
  unsigned width=(unsigned)ext->aux;
  if (width!=1 && width!=2 && width!=4) return i;
  /* Peel a narrowing 64->32 AIR_COPY beneath a 32-bit extension so patterns
   * like (uint64_t)(uint32_t)(a * b) expose the 64-bit producer directly to
   * downstream x64 32-bit op narrowing (x64_alu_feeds_zext32). */
  if (width==4 && v->op==AIR_COPY && air_int_width(v->type)==32 &&
      v->a>=b->start && v->a<ext->a && air_int_width(f->v[v->a].type)==64) {
    ext->a=v->a;
    air_local_new_use(uses,ext->a);
    v=&f->v[ext->a];
  }
#if AIR_COMBINE_EXT_MASK
  /* An extension observes only the low width bytes, so a preceding mask
   * that keeps every one of them is transparent. */
  if (v->op==AIR_AND && air_int_width(v->type)>=width*8) {
    unsigned mid=v->a, mslot=v->b;
    if (f->v[mslot].op!=AIR_IMM) { mid=v->b; mslot=v->a; }
    uint64_t low=width==4?UINT32_MAX:((UINT64_C(1)<<(width*8))-1);
    if (f->v[mslot].op==AIR_IMM && air_int_width(f->v[mslot].type)>=width*8 &&
        (f->v[mslot].imm&low)==low) { ext->a=mid; return i; }
  }
#endif
  if ((v->op==AIR_ADD || v->op==AIR_SUB) && air_int_width(v->type)==64 &&
      (f->v[v->a].op==AIR_ZEXT || f->v[v->a].op==AIR_SEXT) &&
      (f->v[v->b].op==AIR_ZEXT || f->v[v->b].op==AIR_SEXT))
    air_local_factor_products(f,b,uses,ext->a,width,i);
  if (air_is_boolean(v) && air_int_width(v->type)==64) return ext->a;
  if (air_int_width(v->type)==64) {
    AirLocalBits bits=air_local_bits(f,v);
    uint64_t need=ext->op==AIR_ZEXT?(UINT64_MAX<<(width*8))
                                   :(UINT64_MAX<<(width*8-1));
    if ((bits.zero&need)==need) return ext->a;
    if (ext->op == AIR_SEXT && width == 4 &&
        (v->op == AIR_ADD || v->op == AIR_MUL) &&
        air_local_s32_ceiling(f, v, 4) < (UINT64_C(1) << 31))
      return ext->a;
    if (ext->op==AIR_SEXT && v->op==AIR_SAR && f->v[v->b].op==AIR_IMM &&
        (f->v[v->b].imm&63u)>=64u-width*8u)
      return ext->a;
  }
  /* NSW32 SEXT(4) elision and pushdown:
   * 1) If v is ADD/SUB/MUL/NEG with proven 32-bit no-signed-wrap and its
   *    operands are already sign-extended 32-bit on a 64-bit carrier, the
   *    64-bit result already equals sext32(v), so SEXT(4) is redundant.
   * 2) Otherwise, for single-use ADD/SUB/MUL.nsw32 with an int32 constant
   *    (MUL restricted to scale factors 2/4/8), push SEXT(4) onto the variable
   *    operand in place so SEXT(ADD.nsw(x, c), 4) -> ADD.nsw(SEXT(x, 4), c),
   *    exposing ((idx + c) << s) directly to addressing-mode folding. */
  if (ext->op==AIR_SEXT && width==4 && air_val_has_nsw32(v) && !v->aux && !v->symbol_kind) {
    if (air_int_width(v->type)==64) {
      int a_sext=air_kb_ext_mask_has(air_kb_ext_mask(air_kb_value(f,v->a,NULL,0,3)),1,4);
      if (v->op==AIR_NEG && a_sext) return ext->a;
      if ((v->op==AIR_ADD || v->op==AIR_SUB || v->op==AIR_MUL) && a_sext &&
          air_kb_ext_mask_has(air_kb_ext_mask(air_kb_value(f,v->b,NULL,0,3)),1,4))
        return ext->a;
    }
    if ((v->op==AIR_ADD || v->op==AIR_SUB || v->op==AIR_MUL) &&
        air_int_width(v->type)>=32 && air_local_only_user(uses,f,b,ext->a,i)) {
      unsigned x=v->a, c=v->b;
      if (v->op!=AIR_SUB && f->v[x].op==AIR_IMM && f->v[c].op!=AIR_IMM) {
        unsigned tmp=x; x=c; c=tmp;
      }
      if (f->v[c].op==AIR_IMM && !f->v[c].symbol_kind && f->v[x].op!=AIR_IMM &&
          x>=b->start && x<ext->a && c>=b->start && c<ext->a &&
          air_int_width(f->v[x].type)>=32) {
        int64_t sc=(int64_t)(int32_t)(uint32_t)f->v[c].imm;
        int ok_const=(v->op==AIR_MUL) ? (sc==2 || sc==4 || sc==8) : 1;
        int c_ready=(air_int_width(f->v[c].type)==64 && (int64_t)f->v[c].imm==sc);
        if (ok_const && !c_ready && air_int_width(f->v[c].type)==32 &&
            air_local_only_user(uses,f,b,c,ext->a)) {
          f->v[c].type=ext->type;
          f->v[c].imm=(uint64_t)sc;
          c_ready=1;
        }
        if (ok_const && c_ready) {
          unsigned vid=ext->a;
          AirOp orig_op=v->op;
          uint8_t orig_flags=v->flags;
          int v_line=v->line;
          unsigned v_dbg=v->debug_location;
          f->v[vid]=(AirValue){.op=AIR_SEXT,.type=ext->type,.a=x,.aux=4,
                               .line=v_line,.debug_location=v_dbg};
          *ext=(AirValue){.op=orig_op,.type=ext->type,.a=vid,.b=c,
                          .flags=(uint8_t)(orig_flags|AIR_FLAG_NSW|AIR_FLAG_NSW32),
                          .line=ext->line,.debug_location=ext->debug_location};
          air_local_new_use(uses,c);
          return i;
        }
      }
    }
  }
  if (v->op!=AIR_LOAD || (v->aux&~31) || air_int_width(v->type)!=64) return i;
  unsigned bytes=(unsigned)v->aux&15u, is_signed=(unsigned)v->aux&16u;
  if (width<bytes || (bytes!=1 && bytes!=2 && bytes!=4)) return i;
  unsigned want=ext->op==AIR_SEXT?16u:0u;
  if (width>bytes) return !is_signed || want ? ext->a : i;
  if (is_signed!=want) {
    if (!air_local_only_user(uses,f,b,ext->a,i)) return i;
    v->aux=(int)(bytes|want);
    if (cache->count && f->v[v->a].op==AIR_FRAME_ADDR) cache->count=0;
  }
  return ext->a;
}

/* Translations and XOR by a fixed word are bijections, including at the
 * wrap point. Cancellation is only valid for equality, not ordering. */
static inline int air_local_equal_inputs(const AirFunction *f, const AirValue *v,
                                         unsigned *out_x, unsigned *out_y) {
  const AirValue *a=&f->v[v->a], *b=&f->v[v->b];
  if (v->aux>AIR_CC_NE || a->op!=b->op) return 0;
  unsigned width=air_int_width(a->type);
  if (!width || air_int_width(b->type)!=width) return 0;
  unsigned x,y;
  if (a->op==AIR_BNOT || a->op==AIR_NEG) {
    /* Both wrappers are bijections modulo the width, so equality of the
     * results is equality of the operands. Ordering is excluded above. */
    x=a->a; y=b->a;
    if (x==UINT32_MAX || y==UINT32_MAX) return 0;
  } else if (a->op==AIR_ADD || a->op==AIR_SUB || a->op==AIR_XOR) {
    int commutes=a->op!=AIR_SUB;
    if (a->a==b->a) { x=a->b; y=b->b; }
    else if (a->b==b->b) { x=a->a; y=b->a; }
    else if (commutes && a->a==b->b) { x=a->b; y=b->a; }
    else if (commutes && a->b==b->a) { x=a->a; y=b->b; }
    else return 0;
  } else return 0;
  if (air_int_width(f->v[x].type)!=width || air_int_width(f->v[y].type)!=width)
    return 0;
  *out_x=x; *out_y=y;
  return 1;
}

/* lt, eq, gt masks; equality is shared, ordering needs one signedness. */
static int air_local_cc_family(int cc) {
  return cc<=AIR_CC_NE?0:cc<=AIR_CC_SGE?1:2;
}

/* Swapping the operands of a comparison swaps its ordered predicate. */
static inline AirCc air_local_cc_swapped(AirCc cc) {
  switch (cc) {
  case AIR_CC_SLT: return AIR_CC_SGT;
  case AIR_CC_SGT: return AIR_CC_SLT;
  case AIR_CC_SLE: return AIR_CC_SGE;
  case AIR_CC_SGE: return AIR_CC_SLE;
  case AIR_CC_ULT: return AIR_CC_UGT;
  case AIR_CC_UGT: return AIR_CC_ULT;
  case AIR_CC_ULE: return AIR_CC_UGE;
  case AIR_CC_UGE: return AIR_CC_ULE;
  default: return cc;
  }
}

static int air_local_cc_mask(int cc) {
  static const unsigned masks[]={2,5,1,3,4,6,1,3,4,6};
  return (int)masks[cc];
}

static inline int air_local_candidate(AirOp op, AirOp lhs, AirOp rhs) {
  /* The local combine rule's producer opcodes fit in one word. Other
   * producers cannot match and must not become out-of-range shifts. */
#define OPBIT(x) (UINT64_C(1) << AIR_##x)
#define BITS (OPBIT(ZEXT)|OPBIT(LOAD)|OPBIT(AND)|OPBIT(OR)|OPBIT(ICMP)|OPBIT(FCMP)|OPBIT(ZERO))
/* Producers whose known bits can prove a general 0/1 value. */
#define ZERO_ONE (OPBIT(ICMP)|OPBIT(FCMP)|OPBIT(ZERO)|OPBIT(AND)|OPBIT(OR)|\
                  OPBIT(XOR)|OPBIT(BNOT)|OPBIT(ZEXT)|OPBIT(SHR)|OPBIT(SHL)|\
                  OPBIT(SELECT)|OPBIT(IMM))
  static const uint64_t shape[AIR_OP_COUNT]={
    [AIR_ADD]=OPBIT(ADD)|OPBIT(SUB)|OPBIT(SELECT)|OPBIT(MUL),
    [AIR_SUB]=OPBIT(ADD)|OPBIT(SUB)|ZERO_ONE|OPBIT(MUL),
    [AIR_MUL]=ZERO_ONE,
    [AIR_AND]=BITS|OPBIT(SHR)|OPBIT(BNOT)|OPBIT(XOR)|OPBIT(SELECT),
    [AIR_OR]=BITS|OPBIT(BNOT)|OPBIT(XOR)|OPBIT(SELECT),
    [AIR_XOR]=OPBIT(XOR)|ZERO_ONE,
    [AIR_ICMP]=BITS|OPBIT(SUB)|OPBIT(ADD)|OPBIT(XOR)|OPBIT(IMM)|OPBIT(SELECT)|
               OPBIT(BNOT)|OPBIT(NEG),
    [AIR_UDIV]=OPBIT(SELECT)|OPBIT(IMM),
    [AIR_UMOD]=OPBIT(IMM), [AIR_SMOD]=OPBIT(IMM), [AIR_UMULHI]=OPBIT(IMM),
    [AIR_SHL]=OPBIT(SHL)|OPBIT(SHR)|OPBIT(AND), [AIR_SHR]=OPBIT(SHR), [AIR_SAR]=OPBIT(SAR)
  };
  _Static_assert(AIR_SAR<64 && AIR_LOAD<64 && AIR_SELECT<64 && AIR_UMOD<64 &&
                 AIR_SMOD<64 && AIR_UMULHI<64,
                 "extend local combine producer opcode mask");
#undef ZERO_ONE
#undef BITS
#undef OPBIT
  unsigned a=(unsigned)lhs, b=(unsigned)rhs;
  return (((a<64 ? shape[op]>>a : 0)|(b<64 ? shape[op]>>b : 0))&1u) ||
         (op==AIR_XOR && lhs==AIR_AND && rhs==AIR_AND);
}

/* Recover min/max from operands, not a symbol name. Only compare-and-
 * select of the very same values qualifies. Do not assume bounds ordered. */
typedef struct {
  unsigned input, literal;
  int family, max;
} AirLocalBound;

static inline int air_local_bound(const AirFunction *f, const AirValue *v,
                                   AirLocalBound *out) {
  if (v->op != AIR_SELECT || air_int_width(v->type) != 64) return 0;
  const AirValue *p = &f->v[v->a];
  if (p->op != AIR_ICMP || p->aux < AIR_CC_SLT || p->aux > AIR_CC_UGE)
    return 0;
  int direct = p->a == v->b && p->b == v->c;
  if (!direct && (p->a != v->c || p->b != v->b)) return 0;
  if (f->v[v->b].type != v->type || f->v[v->c].type != v->type) return 0;
  int gt = p->aux == AIR_CC_SGT || p->aux == AIR_CC_SGE ||
           p->aux == AIR_CC_UGT || p->aux == AIR_CC_UGE;
  int bc = f->v[v->b].op == AIR_IMM, cc = f->v[v->c].op == AIR_IMM;
  if (bc == cc) return 0;
  *out = (AirLocalBound){bc ? v->c : v->b, bc ? v->b : v->c,
                        air_local_cc_family(p->aux), gt ^ !direct};
  return 1;
}

static inline unsigned air_local_fold_bounds(const AirFunction *f, unsigned i) {
  AirLocalBound outer, inner;
  if (!air_local_bound(f, &f->v[i], &outer) ||
      !air_local_bound(f, &f->v[outer.input], &inner) ||
      outer.family != inner.family || f->v[i].type != f->v[inner.literal].type)
    return i;
  unsigned w = air_int_width(f->v[i].type);
  if (!w) return i;
  AirCc cc = outer.family == 1
              ? (outer.max ? AIR_CC_SLE : AIR_CC_SGE)
              : (outer.max ? AIR_CC_ULE : AIR_CC_UGE);
  int nonrestrictive = (int)air_eval_icmp_width(cc, w, f->v[outer.literal].imm,
                                                f->v[inner.literal].imm);
  if (outer.max == inner.max) return nonrestrictive ? outer.input : i;
  /* With opposite directions, equal or crossed bounds force a constant. */
  AirCc opposite = outer.family == 1
                    ? (outer.max ? AIR_CC_SGE : AIR_CC_SLE)
                    : (outer.max ? AIR_CC_UGE : AIR_CC_ULE);
  return air_eval_icmp_width(opposite, w, f->v[outer.literal].imm,
                             f->v[inner.literal].imm) ? outer.literal : i;
}

/* Recover a genuine ordered min/max select: SELECT(ICMP(p, x, y), arms) where
 * the arms are exactly x and y in either order and p is an ordering predicate.
 * Unlike the pair rules this does inspect the selector, so callers that need a
 * real min/max (not just an arm-swapped pair) use it. */
typedef struct {
  unsigned x, y;
  int max, family;
} AirLocalMinMax;

static inline int air_local_minmax(const AirFunction *f, const AirValue *v,
                                   AirLocalMinMax *out) {
  if (v->op != AIR_SELECT || !air_int_width(v->type)) return 0;
  const AirValue *p = &f->v[v->a];
  if (p->op != AIR_ICMP || p->aux < AIR_CC_SLT || p->aux > AIR_CC_UGE)
    return 0;
  int direct = p->a == v->b && p->b == v->c;
  if (!direct && (p->a != v->c || p->b != v->b)) return 0;
  if (f->v[v->b].type != v->type || f->v[v->c].type != v->type) return 0;
  int family = air_local_cc_family(p->aux);
  if (!family) return 0;
  int less = p->aux == AIR_CC_SLT || p->aux == AIR_CC_SLE ||
             p->aux == AIR_CC_ULT || p->aux == AIR_CC_ULE;
  *out = (AirLocalMinMax){p->a, p->b, less == direct ? 0 : 1, family};
  return 1;
}

/* Min/max pair algebra: select(c, x, y) OP select(c, y, x) = x OP y for a
 * commutative OP, whatever c computes. The generated fragments only check the
 * shared condition and the exact arm swap; this wrapper commits the edit and
 * keeps both operands' uses. */
static inline int air_local_minmax_pair(AirFunction *f, AirLocalUses *uses,
                                        unsigned i) {  if (!air_local_can_combine(f,uses)) return 0;
  unsigned outer = i;
  unsigned x = UINT32_MAX, y = UINT32_MAX;
  (void)x;
  (void)y;
  switch (f->v[i].op) {
  case AIR_ADD: {
#define AIR_INTEGER_MINMAX_PAIR_ADD
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_PAIR_ADD
    break;
  }
  case AIR_AND: {
#define AIR_INTEGER_MINMAX_PAIR_AND
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_PAIR_AND
    break;
  }
  case AIR_OR: {
#define AIR_INTEGER_MINMAX_PAIR_OR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_PAIR_OR
    break;
  }
  case AIR_XOR: {
#define AIR_INTEGER_MINMAX_PAIR_XOR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_PAIR_XOR
    break;
  }
  case AIR_MUL: {
#define AIR_INTEGER_MINMAX_PAIR_MUL
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_PAIR_MUL
    break;
  }
  case AIR_ICMP: {
    if (f->v[i].aux == AIR_CC_EQ) {
#define AIR_INTEGER_MINMAX_PAIR_EQ
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_PAIR_EQ
    } else if (f->v[i].aux == AIR_CC_NE) {
#define AIR_INTEGER_MINMAX_PAIR_NE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_PAIR_NE
    }
    break;
  }
  default: return 0;
  }
  if (x == UINT32_MAX || y == UINT32_MAX) return 0;
  AirValue *v = &f->v[i];
  v->a = x;
  v->b = y;
  air_local_new_use(uses, x);
  air_local_new_use(uses, y);
  return 1;
}

/* ABS/sign-bit comparison form: select(c, x, -x) == 0 is x == 0 (and the NE
 * form is x != 0) for every selector c. Only the selected operand changes. */
static inline int air_local_select_neg_zero(AirFunction *f, AirLocalUses *uses,
                                            unsigned i) {
  if (!air_local_can_combine(f,uses) || f->v[i].op != AIR_ICMP) return 0;
  unsigned outer = i;
  unsigned value = UINT32_MAX;
  (void)value;
#define AIR_INTEGER_SELECT_NEG_ZERO
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SELECT_NEG_ZERO
  if (value == UINT32_MAX) return 0;
  AirValue *v = &f->v[i];
  unsigned other = f->v[v->a].op == AIR_SELECT ? v->b : v->a;
  v->a = value;
  v->b = other;
  air_local_new_use(uses, value);
  return 1;
}

/* Nested min/max absorption: return the surviving value id, or UINT32_MAX. */
static inline unsigned air_local_minmax_absorb(const AirFunction *f, unsigned i) {
  unsigned outer = i;
  unsigned kept = UINT32_MAX;
  (void)outer;
  (void)kept;
#define AIR_INTEGER_MINMAX_ABSORB
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_ABSORB
  return kept;
}

/* Dominant bound of two same-direction literal bounds: survivor or UINT32_MAX. */
static inline unsigned air_local_minmax_bound(const AirFunction *f, unsigned i) {
  unsigned outer = i;
  unsigned survivor = UINT32_MAX;
  (void)outer;
  (void)survivor;
#define AIR_INTEGER_MINMAX_BOUND_DOMINANCE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_BOUND_DOMINANCE
  return survivor;
}

/* Normalize an ordered compare of a genuine min/max pair. */
static inline int air_local_minmax_order(AirFunction *f, AirLocalUses *uses,
                                         unsigned i) {
  unsigned outer = i;
  AirCc normalized = AIR_CC_EQ;
  unsigned first = UINT32_MAX, second = UINT32_MAX;
  (void)outer; (void)normalized; (void)first; (void)second;
#define AIR_INTEGER_MINMAX_ORDER_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_ORDER_COMPARE
  if (first == UINT32_MAX || second == UINT32_MAX) return 0;
  AirValue *v = &f->v[i];
  v->aux = normalized;
  v->a = first;
  v->b = second;
  air_local_new_use(uses, first);
  air_local_new_use(uses, second);
  return 1;
}

/* select(c,x,-x) + select(c,-x,x) is zero; return whether it was committed. */
static inline int air_local_minmax_neg_sum(AirFunction *f, unsigned i) {
  unsigned outer = i;
  int cancelled = 0;
  (void)outer;
  (void)cancelled;
#define AIR_INTEGER_MINMAX_NEG_SUM
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MINMAX_NEG_SUM
  if (!cancelled) return 0;
  air_local_imm(&f->v[i], 0);
  return 1;
}

/* Interpret an inclusive integer comparison as x >= bound or x <= bound,
 * with either operand order. Keep the comparison's signedness. */
static inline int air_local_interval_end(const AirFunction *f, const AirValue *v,
                                         unsigned *x, unsigned *bound, int *lower) {
  if (v->op != AIR_ICMP ||
      (v->aux != AIR_CC_SLE && v->aux != AIR_CC_SGE &&
       v->aux != AIR_CC_ULE && v->aux != AIR_CC_UGE)) return 0;
  int ac = f->v[v->a].op == AIR_IMM, bc = f->v[v->b].op == AIR_IMM;
  if (ac == bc || air_int_width(f->v[v->a].type) != 64 ||
                  air_int_width(f->v[v->b].type) != 64) return 0;
  *x = ac ? v->b : v->a;
  *bound = ac ? v->a : v->b;
  *lower = (v->aux == AIR_CC_SGE || v->aux == AIR_CC_UGE) ^ ac;
  return 1;
}

static inline int air_local_fold_interval(AirFunction *f, const AirBlock *blk,
                                          AirLocalUses *uses, unsigned i) {
  AirValue *v = &f->v[i], *a = &f->v[v->a], *b = &f->v[v->b];
  unsigned x, y, lo, hi;
  int alower, blower;
  if (!air_local_interval_end(f, a, &x, &lo, &alower) ||
      !air_local_interval_end(f, b, &y, &hi, &blower) ||
      x != y || air_int_width(f->v[x].type) != 64 ||
      alower == blower || air_local_cc_family(a->aux) != air_local_cc_family(b->aux))
    return 0;
  if (!alower) { unsigned t = lo; lo = hi; hi = t; }
  uint64_t low = f->v[lo].imm, high = f->v[hi].imm;
  if (!air_fold_icmp(a->aux < AIR_CC_ULT ? AIR_CC_SLE : AIR_CC_ULE, low, high)) {
    air_local_imm(v, 0);
    return 1;
  }
  if (high - low == UINT64_MAX) {
    air_local_imm(v, 1);
    return 1;
  }
  if (!air_local_only_user(uses, f, blk, v->a, i) ||
      !air_local_only_user(uses, f, blk, v->b, i)) return 0;
  /* Reuse the two old comparisons. Unsigned subtraction wraps exactly
   * the values below the lower bound out of the accepted interval. */
  unsigned lit = v->a < v->b ? v->a : v->b;
  unsigned delta = v->a < v->b ? v->b : v->a;
  f->v[lit] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = high - low,
                        .line = f->v[lit].line};
  f->v[delta] = (AirValue){.op = AIR_SUB, .type = AIR_U64, .a = x, .b = lo,
                          .line = f->v[delta].line};
  v->op = AIR_ICMP; v->aux = AIR_CC_ULE; v->a = delta; v->b = lit;
  air_local_new_use(uses, x); air_local_new_use(uses, lo);
  return 1;
}

static inline int air_local_xor_literal_compare(unsigned width, AirCc cc,
                                                uint64_t key, uint64_t literal,
                                                uint64_t *adjusted) {
  (void)width; (void)cc; (void)key; (void)literal; (void)adjusted;
#define AIR_INTEGER_XOR_LITERAL_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_XOR_LITERAL_COMPARE
  return 0;
}

/* -x CMP C is x CMP -C for equality; ordering needs no-wrap arithmetic. */
static inline int air_local_negate_literal_compare(unsigned width, AirCc cc,
                                                    uint64_t literal,
                                                    uint64_t *adjusted) {
  (void)width; (void)cc; (void)literal; (void)adjusted;
#define AIR_INTEGER_NEGATE_LITERAL_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_NEGATE_LITERAL_COMPARE
  return 0;
}

/* ~x CMP 0 is x CMP all-ones at the same width. */
static inline int air_local_not_zero_compare(unsigned width, AirCc cc,
                                             uint64_t zero, uint64_t *all_bits) {
  (void)width; (void)cc; (void)zero; (void)all_bits;
#define AIR_INTEGER_NOT_ZERO_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_NOT_ZERO_COMPARE
  return 0;
}

/* A 0/1 producer compared EQ with one is the producer itself. */
static inline int air_local_boolean_one_predicate(unsigned width, AirCc cc,
                                                   uint64_t literal) {
  (void)width; (void)cc; (void)literal;
#define AIR_INTEGER_BOOLEAN_ONE_EQUALITY
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_BOOLEAN_ONE_EQUALITY
  return 0;
}

/* select c, 0, 1 is the logical not of c. */
static inline int air_local_select_zero_one(unsigned width, uint64_t yes,
                                             uint64_t no) {
  (void)width; (void)yes; (void)no;
#define AIR_INTEGER_SELECT_ZERO_ONE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SELECT_ZERO_ONE
  return 0;
}

/* select c, 1, 0 is the 0/1 predicate c != 0. */
static inline int air_local_select_one_zero(unsigned width, uint64_t yes,
                                             uint64_t no, AirCc *normalized) {
  (void)width; (void)yes; (void)no; (void)normalized;
#define AIR_INTEGER_SELECT_ONE_ZERO
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SELECT_ONE_ZERO
  return 0;
}

/* A 0/1 word XOR 1 is its logical complement. */
static inline int air_local_boolean_xor_mask(unsigned width, uint64_t mask) {
  (void)width; (void)mask;
#define AIR_INTEGER_BOOLEAN_XOR_ONE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_BOOLEAN_XOR_ONE
  return 0;
}

/* x & 1 is 0/1, so its NE-zero comparison is the masked value. */
static inline int air_local_mask_one_nonzero_predicate(unsigned width, AirCc cc,
                                                        uint64_t mask) {
  (void)width; (void)cc; (void)mask;
#define AIR_INTEGER_MASK_ONE_NONZERO_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MASK_ONE_NONZERO_COMPARE
  return 0;
}

/* Known bits prove a word is 0/1; the capture is its value id. */
static inline unsigned air_local_truth_valued(const AirFunction *f, unsigned value) {
  unsigned truth=UINT32_MAX;
  (void)truth;
#define AIR_INTEGER_TRUTH_VALUED
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_TRUTH_VALUED
  return truth;
}

/* One value is a logical inverse of a proven 0/1 truth. */
static inline int air_local_logical_inverse_pair(const AirFunction *f, unsigned truth,
                                                 unsigned inverse) {
  (void)truth; (void)inverse;
#define AIR_INTEGER_LOGICAL_INVERSE_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_LOGICAL_INVERSE_PAIR
  return 0;
}

/* AND of a truth and its inverse annihilates; OR and XOR fill. The pair may
 * be in either operand order, so both orientations are tried. */
static inline int air_local_logical_inverse(AirFunction *f, unsigned i) {
  AirValue *v=&f->v[i];
  AirOp outer=v->op;
  unsigned lhs=v->a, rhs=v->b;
  for (unsigned order=0; order<2; ++order) {
    unsigned truth=air_local_truth_valued(f, order?rhs:lhs);
    if (truth==UINT32_MAX) continue;
    if (!air_local_logical_inverse_pair(f, truth, order?lhs:rhs)) continue;
    air_local_imm(v, outer==AIR_AND?0:1);
    v->b=0; v->aux=0;
    return 1;
  }
  return 0;
}

/* General 0/1 value class: known bits leave at most bit zero set. Kept as a
 * separate proof and kind from truth_value, which serves the logical-inverse
 * family above. */
static inline unsigned air_local_zero_one_valued(const AirFunction *f, unsigned value) {
  unsigned zero_one=UINT32_MAX;
  (void)zero_one;
#define AIR_INTEGER_ZERO_ONE_VALUED
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ZERO_ONE_VALUED
  return zero_one;
}

/* A 0/1 value compared EQ with one (or NE with zero) is the value. */
static inline int air_local_zero_one_is_one(AirCc cc, uint64_t literal) {
  (void)cc; (void)literal;
#define AIR_INTEGER_ZERO_ONE_IS_ONE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ZERO_ONE_IS_ONE
  return 0;
}

/* A 0/1 value compared EQ with zero (or NE with one) is its negation. */
static inline int air_local_zero_one_is_not_one(AirCc cc, uint64_t literal) {
  (void)cc; (void)literal;
#define AIR_INTEGER_ZERO_ONE_IS_NOT_ONE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ZERO_ONE_IS_NOT_ONE
  return 0;
}

/* The product of two 0/1 values is their AND. */
static inline void air_local_zero_one_multiply(AirFunction *f, unsigned i) {
  AirValue *v=&f->v[i];
  if (!air_int_width(v->type)) return;
  unsigned left=air_local_zero_one_valued(f, v->a);
  if (left==UINT32_MAX || f->v[left].type!=v->type) return;
  unsigned right=air_local_zero_one_valued(f, v->b);
  if (right==UINT32_MAX || f->v[right].type!=v->type) return;
  v->op=AIR_AND; v->a=left; v->b=right; v->aux=0;
}

/* select z, 1, 0 is z when z is already 0/1. */
static inline int air_local_select_zero_one_class(unsigned width, uint64_t yes,
                                                   uint64_t no) {
  (void)width; (void)yes; (void)no;
#define AIR_INTEGER_SELECT_ZERO_ONE_CLASS
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SELECT_ZERO_ONE_CLASS
  return 0;
}

/* z + 1 is 1 or 2, so comparing it with those literals decides z. */
static inline int air_local_add_one_compare_keep(unsigned width, AirCc cc,
                                                 uint64_t literal) {
  (void)width; (void)cc; (void)literal;
#define AIR_INTEGER_ADD_ONE_COMPARE_KEEP
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ADD_ONE_COMPARE_KEEP
  return 0;
}

static inline int air_local_add_one_compare_negate(unsigned width, AirCc cc,
                                                   uint64_t literal) {
  (void)width; (void)cc; (void)literal;
#define AIR_INTEGER_ADD_ONE_COMPARE_NEGATE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ADD_ONE_COMPARE_NEGATE
  return 0;
}

/* 1 - z is !z for a 0/1 z; only the exact left literal one is admitted. */
static inline int air_local_one_minus_zero_one(unsigned width, uint64_t one) {
  (void)width; (void)one;
#define AIR_INTEGER_ONE_MINUS_ZERO_ONE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ONE_MINUS_ZERO_ONE
  return 0;
}

/* A 0/1 value OR-ed with one is one. */
static inline int air_local_zero_one_or_one_mask(unsigned width, uint64_t mask) {
  (void)width; (void)mask;
#define AIR_INTEGER_ZERO_ONE_OR_ONE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ZERO_ONE_OR_ONE
  return 0;
}

/* z1 + z2 - z1*z2 (or z1*z2 already canonicalized to z1 & z2) is z1 | z2
 * for 0/1 values. Only the outer SUB changes; the inner views stay live. */
static inline int air_local_zero_one_or_sum(AirFunction *f, AirLocalUses *uses,
                                            unsigned i) {
  AirValue *v=&f->v[i];
  if (v->op!=AIR_SUB || !air_int_width(v->type)) return 0;
  AirValue *add=&f->v[v->a], *product=&f->v[v->b];
  if (add->op!=AIR_ADD || (product->op!=AIR_MUL && product->op!=AIR_AND) ||
      add->type!=v->type || product->type!=v->type) return 0;
  unsigned x, y;
  if (add->a==product->a && add->b==product->b) { x=add->a; y=add->b; }
  else if (add->a==product->b && add->b==product->a) { x=add->a; y=add->b; }
  else return 0;
  unsigned left=air_local_zero_one_valued(f, x);
  if (left==UINT32_MAX) return 0;
  unsigned right=air_local_zero_one_valued(f, y);
  if (right==UINT32_MAX || f->v[x].type!=v->type || f->v[y].type!=v->type) return 0;
  v->op=AIR_OR; v->a=x; v->b=y; v->aux=0;
  air_local_new_use(uses,x); air_local_new_use(uses,y);
  return 1;
}

/* 1 - z is !z for a 0/1 z. Only the exact left literal one is admitted:
 * 0 - z is negation, which is all ones for z=1, not zero. */
static inline int air_local_one_minus_zero_one_rule(AirFunction *f, unsigned i) {
  AirValue *v=&f->v[i];
  if (v->op!=AIR_SUB || !air_int_width(v->type)) return 0;
  AirValue *lhs=&f->v[v->a], *rhs=&f->v[v->b];
  if (lhs->op!=AIR_IMM || rhs->type!=v->type) return 0;
  unsigned z=air_local_zero_one_valued(f, v->b);
  if (z==UINT32_MAX) return 0;
  if (!air_local_one_minus_zero_one(air_int_width(v->type), lhs->imm)) return 0;
  v->op=AIR_ZERO; v->a=z; v->b=0; v->aux=0;
  return 1;
}

typedef struct {
  unsigned input, filter;
  uint64_t mask, expected;
} AirLocalMaskEq;

static inline int air_local_mask_eq(const AirFunction *f, unsigned cmp,
                                    AirLocalMaskEq *out) {
  const AirValue *test=&f->v[cmp];
  if (test->op!=AIR_ICMP || test->aux!=AIR_CC_EQ) return 0;
  unsigned filter=test->a, literal=test->b;
  if (f->v[filter].op==AIR_IMM) { unsigned tmp=filter; filter=literal; literal=tmp; }
  const AirValue *bits=&f->v[filter], *expect=&f->v[literal];
  if (bits->op!=AIR_AND || expect->op!=AIR_IMM || expect->type!=bits->type)
    return 0;
  unsigned input=bits->a, mask=bits->b;
  if (f->v[input].op==AIR_IMM) { unsigned tmp=input; input=mask; mask=tmp; }
  const AirValue *m=&f->v[mask], *x=&f->v[input];
  if (m->op!=AIR_IMM || x->op==AIR_IMM || m->type!=bits->type || x->type!=bits->type)
    return 0;
  *out=(AirLocalMaskEq){input,filter,m->imm,expect->imm};
  return 1;
}

static inline int air_local_merge_mask_equalities(unsigned width, uint64_t lm,
                                                  uint64_t lv, uint64_t rm,
                                                  uint64_t rv, uint64_t *mask,
                                                  uint64_t *expected) {
  (void)width; (void)lm; (void)lv; (void)rm; (void)rv; (void)mask; (void)expected;
#define AIR_INTEGER_MERGE_MASK_EQUALITIES
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MERGE_MASK_EQUALITIES
  return 0;
}

static inline int air_local_fold_mask_equalities(AirFunction *f, const AirBlock *blk,
                                                 AirLocalUses *uses, unsigned i) {
  AirValue *v=&f->v[i];
  unsigned first=v->a, second=v->b;
  if (first>second) { unsigned tmp=first; first=second; second=tmp; }
  if (first==second || first<blk->start || f->v[first].type!=v->type ||
      f->v[second].type!=v->type) return 0;
  AirLocalMaskEq a,b;
  uint64_t mask,expected;
  if (!air_local_mask_eq(f,first,&a) || !air_local_mask_eq(f,second,&b) ||
      a.input!=b.input || a.filter<blk->start || b.filter<blk->start ||
      !air_local_merge_mask_equalities(air_int_width(f->v[a.input].type),
                                       a.mask,a.expected,b.mask,b.expected,
                                       &mask,&expected) ||
      !air_local_only_user(uses,f,blk,first,i) ||
      !air_local_only_user(uses,f,blk,second,i) ||
      !air_local_only_user(uses,f,blk,a.filter,first) ||
      !air_local_only_user(uses,f,blk,b.filter,second))
    return 0;

  /* The first filter precedes both comparisons, and the original source
   * precedes that filter. Reuse three now-dead pure definitions; do not
   * touch the source or any other, possibly observable, evaluation. */
  AirType type=f->v[a.input].type;
  air_local_imm(&f->v[a.filter],mask);
  f->v[a.filter].a=f->v[a.filter].b=0;
  air_local_imm(&f->v[first],expected);
  f->v[first].type=type;
  f->v[first].a=f->v[first].b=f->v[first].aux=0;
  f->v[second].op=AIR_AND;
  f->v[second].type=type;
  f->v[second].a=a.input;
  f->v[second].b=a.filter;
  f->v[second].aux=0;
  v->op=AIR_ICMP; v->aux=AIR_CC_EQ; v->a=second; v->b=first;
  air_local_new_use(uses,a.input);
  air_local_new_use(uses,a.filter);
  air_local_new_use(uses,first);
  air_local_new_use(uses,second);
  return 1;
}

static inline int air_local_or_covers_word(unsigned width, uint64_t keep,
                                           uint64_t forced) {
  (void)width; (void)keep; (void)forced;
#define AIR_INTEGER_OR_COVERED_MASK
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_OR_COVERED_MASK
  return 0;
}

static inline int air_local_fold_covered_mask(AirFunction *f, const AirBlock *blk,
                                              AirLocalUses *uses, unsigned i) {
  AirValue *v=&f->v[i];
  unsigned filter=v->a, outer=v->b;
  if (f->v[filter].op==AIR_IMM) { unsigned tmp=filter; filter=outer; outer=tmp; }
  const AirValue *bits=&f->v[filter], *force=&f->v[outer];
  if (filter<blk->start || bits->op!=AIR_AND || force->op!=AIR_IMM ||
      bits->type!=v->type || force->type!=v->type) return 0;
  unsigned input=bits->a, mask=bits->b;
  if (f->v[input].op==AIR_IMM) { unsigned tmp=input; input=mask; mask=tmp; }
  const AirValue *keep=&f->v[mask], *x=&f->v[input];
  if (keep->op!=AIR_IMM || x->op==AIR_IMM || keep->type!=v->type || x->type!=v->type ||
      !air_local_or_covers_word(air_int_width(v->type),keep->imm,force->imm) ||
      !air_local_only_user(uses,f,blk,filter,i))
    return 0;

  /* Drop only a pure, dead intermediate; OR still consumes the original
   * input and literal. This does not materialize a new constant. */
  v->a=input; v->b=outer;
  air_local_new_use(uses,input);
  return 1;
}

static inline int air_local_compact_mask_union(unsigned width, uint64_t lhs_mask,
                                                uint64_t rhs_mask, uint64_t *combined) {
  (void)width; (void)lhs_mask; (void)rhs_mask; (void)combined;
#define AIR_INTEGER_COMMON_MASK_UNION
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_COMMON_MASK_UNION
  return 0;
}

static inline int air_local_compact_mask_xor(unsigned width, uint64_t lhs_mask,
                                             uint64_t rhs_mask, uint64_t *combined) {
  (void)width; (void)lhs_mask; (void)rhs_mask; (void)combined;
#define AIR_INTEGER_COMMON_MASK_XOR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_COMMON_MASK_XOR
  return 0;
}

static inline int air_local_fold_common_word_masks(AirFunction *f, const AirBlock *blk,
                                                   AirLocalUses *uses, unsigned i) {
  AirValue *v=&f->v[i], *l=&f->v[v->a], *r=&f->v[v->b];
  if (v->a<blk->start || v->b<blk->start || l->type!=v->type || r->type!=v->type ||
      !air_local_can_combine(f,uses)) return 0;
  unsigned x=l->a, y=r->a, lm=l->b, rm=r->b;
  if (f->v[x].op==AIR_IMM) { unsigned t=x; x=lm; lm=t; }
  if (f->v[y].op==AIR_IMM) { unsigned t=y; y=rm; rm=t; }
  if (x!=y || f->v[x].type!=v->type || f->v[lm].type!=v->type || f->v[rm].type!=v->type ||
      f->v[lm].op!=AIR_IMM || f->v[rm].op!=AIR_IMM) return 0;
  unsigned width=air_int_width(v->type);
  uint64_t combined, lm_value=f->v[lm].imm, rm_value=f->v[rm].imm;
  int admitted=v->op==AIR_OR ? air_local_compact_mask_union(width,lm_value,rm_value,&combined)
                            : air_local_compact_mask_xor(width,lm_value,rm_value,&combined);
  if (!admitted || !air_local_only_user(uses,f,blk,v->a,i) || !air_local_only_user(uses,f,blk,v->b,i))
    return 0;

  /* Do not change the original source or a shared mask. The discarded
   * AND provides a same-block definition for the compact constant. */
  unsigned slot=v->a>v->b?v->a:v->b;
  AirValue *constant=&f->v[slot];
  air_local_imm(constant,combined);
  constant->a=constant->b=0;
  v->op=AIR_AND;
  v->a=x;
  v->b=slot;
  air_local_new_use(uses,x);
  return 1;
}

static inline int air_local_selected_power_shifts(unsigned width, uint64_t yes,
                                                   uint64_t no, unsigned *yes_count,
                                                   unsigned *no_count) {
  (void)width; (void)yes; (void)no; (void)yes_count; (void)no_count;
#define AIR_INTEGER_SELECTED_POWER_SHIFTS
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SELECTED_POWER_SHIFTS
  return 0;
}

static inline void air_local_fold_selected_udiv(AirFunction *f, const AirBlock *blk,
                                                AirLocalUses *uses, unsigned i) {
  AirValue *v=&f->v[i], *sel=&f->v[v->b];
  if (!air_local_can_combine(f,uses) || v->aux || !air_int_width(v->type) ||
      air_int_signed(v->type) ||
      f->v[v->a].type!=v->type || v->b<blk->start || sel->op!=AIR_SELECT ||
      sel->type!=v->type || sel->b<blk->start || sel->c<blk->start ||
      sel->b==sel->c || !air_int_width(f->v[sel->a].type)) return;
  AirValue *yes=&f->v[sel->b], *no=&f->v[sel->c];
  unsigned y,n;
  if (yes->op!=AIR_IMM || no->op!=AIR_IMM || yes->type!=v->type || no->type!=v->type ||
      !air_local_selected_power_shifts(air_int_width(v->type),yes->imm,no->imm,&y,&n) ||
      !air_local_only_user(uses,f,blk,v->b,i) ||
      !air_local_only_user(uses,f,blk,sel->b,v->b) ||
      !air_local_only_user(uses,f,blk,sel->c,v->b)) return;
  /* Retain the selector and dividend edges without moving or copying
   * either evaluation, and replace only exclusively-owned literals. */
  yes->imm=y; no->imm=n; v->op=AIR_SHR;
}

static inline int air_local_one_hot_predicate(unsigned width, AirCc cc, uint64_t mask,
                                              uint64_t literal, AirCc *normalized) {
  (void)width; (void)cc; (void)mask; (void)literal; (void)normalized;
#define AIR_INTEGER_ONE_HOT_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ONE_HOT_COMPARE
  return 0;
}

static inline int air_local_fold_one_hot_compare(AirFunction *f, const AirBlock *blk,
                                                AirLocalUses *uses, unsigned i) {
  AirValue *v=&f->v[i], *rhs=&f->v[v->b];
  const AirValue *masked=&f->v[v->a];
  if (!air_local_can_combine(f,uses) || masked->op!=AIR_AND || rhs->op!=AIR_IMM ||
      masked->type!=rhs->type) return 0;
  const AirValue *x=&f->v[masked->a], *mask=&f->v[masked->b];
  if (x->op==AIR_IMM) { const AirValue *t=x; x=mask; mask=t; }
  AirCc normalized;
  if (mask->op!=AIR_IMM || mask->type!=masked->type || x->type!=masked->type ||
      !air_local_one_hot_predicate(air_int_width(masked->type), (AirCc)v->aux,
                                   mask->imm, rhs->imm, &normalized))
    return 0;
  /* Retain the already-evaluated masked word. EQ-zero is unary; NE-zero
   * can reuse only a dead local literal, not a shared mask or constant. */
  if (normalized==AIR_CC_EQ) {
    v->op=AIR_ZERO;
    v->b=0; v->aux=0;
  } else {
    if (v->b<blk->start || !air_local_only_user(uses,f,blk,v->b,i)) return 0;
    rhs->imm=0;
    v->aux=normalized;
  }
  return 1;
}

static inline int air_local_compact_shifted_mask(unsigned width, AirCc cc,
                                                 uint64_t count, uint64_t mask,
                                                 uint64_t literal, uint64_t *shifted_mask,
                                                 uint64_t *shifted_literal) {
  (void)width; (void)cc; (void)count; (void)mask; (void)literal;
  (void)shifted_mask; (void)shifted_literal;
#define AIR_INTEGER_LOGICAL_SHIFT_MASK_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_LOGICAL_SHIFT_MASK_COMPARE
  return 0;
}

static inline int air_local_fold_shifted_mask_compare(AirFunction *f, const AirBlock *blk,
                                                      AirLocalUses *uses, unsigned i) {
  AirValue *v=&f->v[i], *bits=&f->v[v->a], *rhs=&f->v[v->b];
  if (!air_local_can_combine(f,uses) || bits->op!=AIR_AND || rhs->op!=AIR_IMM ||
      bits->type!=rhs->type || v->a<blk->start) return 0;
  unsigned shift=bits->a, mask=bits->b;
  if (f->v[shift].op==AIR_IMM) { unsigned t=shift; shift=mask; mask=t; }
  AirValue *sh=&f->v[shift];
  const AirValue *m=&f->v[mask];
  if (sh->op!=AIR_SHR || sh->aux || shift<blk->start ||
      m->op!=AIR_IMM || m->type!=bits->type || sh->type!=bits->type) return 0;
  unsigned input=sh->a;
  const AirValue *x=&f->v[input], *n=&f->v[sh->b];
  uint64_t shifted_mask, shifted_literal;
  if (x->type!=bits->type || n->type!=bits->type || n->op!=AIR_IMM ||
      !air_local_compact_shifted_mask(air_int_width(bits->type), (AirCc)v->aux,
                                      n->imm,m->imm,rhs->imm,&shifted_mask,&shifted_literal) ||
      !air_local_only_user(uses,f,blk,shift,v->a) ||
      !air_local_only_user(uses,f,blk,v->a,i))
    return 0;
  int share=shifted_literal==shifted_mask;
  if (!share && shifted_literal!=rhs->imm &&
      (v->b<blk->start || !air_local_only_user(uses,f,blk,v->b,i)))
    return 0;

  /* The old shift is dead and its source already precedes it. Recycle
   * its definition as the new mask; the predicate and its users stay. */
  air_local_imm(sh,shifted_mask);
  sh->a=sh->b=0;
  bits->a=input; bits->b=shift;
  if (share) {
    v->b=shift;
    air_local_new_use(uses,shift);
  } else if (shifted_literal!=rhs->imm) {
    rhs->imm=shifted_literal;
  }
  air_local_new_use(uses,input);
  return 1;
}

static inline int air_local_compact_truth_shifted_mask(unsigned width, uint64_t count,
                                                        uint64_t mask,
                                                        uint64_t *shifted_mask) {
  (void)width; (void)count; (void)mask; (void)shifted_mask;
#define AIR_INTEGER_TRUTH_SHIFT_MASK
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_TRUTH_SHIFT_MASK
  return 0;
}

static inline int air_local_fold_truth_shift_mask(AirFunction *f, const AirBlock *blk,
                                                  AirLocalUses *uses, unsigned i) {
  AirValue *v=&f->v[i];
  /* JNZ observes zero versus nonzero through any chain of COPYs and at
   * most one ZERO around the AND. Keep that chain and the existing branch
   * edges; only move the mask. The inverted spelling starts with the
   * native full-width case. */
  if (blk->exit!=AIR_JNZ || !air_local_can_combine(f,uses)) return 0;
  int inverted=0, chained=0;
  unsigned zero_node=UINT32_MAX;
  for (unsigned cur=blk->result; cur!=i; ) {
    if (cur<=i) return 0;
    const AirValue *t=&f->v[cur];
    if (t->op==AIR_COPY && !t->aux) {
      /* Moving the mask changes its bit positions. A narrowing copy can
       * discard a previously observed bit even though direct JNZ cannot. */
      if (!air_copy_preserves_truth(f->v[t->a].type,t->type)) return 0;
    } else if (t->op==AIR_ZERO && !t->aux && !inverted) {
      inverted=1;
      zero_node=cur;
    } else return 0;
    /* Every link of the chain must be private, or another consumer would
     * see the AND change. */
    if (!air_local_only_user(uses,f,blk,t->a,cur)) return 0;
    chained=1;
    cur=t->a;
  }
  if ((chained && !air_local_only_user(uses,f,blk,blk->result,blk->end)) ||
      (!chained && !air_local_only_user(uses,f,blk,i,blk->end))) return 0;
  if (inverted) {
    const AirValue *test=&f->v[zero_node];
    if (air_int_width(v->type)!=64 ||
        (test->type!=AIR_BOOL && air_int_width(test->type)!=64)) return 0;
  }
  unsigned shift=v->a, constant=v->b;
  if (f->v[shift].op==AIR_IMM) { unsigned t=shift; shift=constant; constant=t; }
  AirValue *sh=&f->v[shift];
  const AirValue *m=&f->v[constant];
  if (shift<blk->start || sh->op!=AIR_SHR || sh->aux || sh->type!=v->type ||
      m->op!=AIR_IMM || m->type!=v->type) return 0;
  unsigned input=sh->a;
  const AirValue *x=&f->v[input], *n=&f->v[sh->b];
  uint64_t shifted_mask;
  if (x->type!=v->type || n->type!=v->type || n->op!=AIR_IMM ||
      !air_local_compact_truth_shifted_mask(air_int_width(v->type), n->imm, m->imm,
                                            &shifted_mask) ||
      /* A moved mask that newly needs a full-width constant load can cost
       * more than the removed shift. Leave that inverted case unchanged. */
      (inverted && m->imm<=UINT32_MAX && shifted_mask>UINT32_MAX) ||
      !air_local_only_user(uses,f,blk,shift,i)) return 0;

  /* Recycle only the dead shift's definition as the moved mask. The source
   * and any effect of producing it stay; the branch condition stays nonzero
   * exactly when the old masked shift was. */
  air_local_imm(sh,shifted_mask);
  sh->a=sh->b=0;
  v->a=input; v->b=shift;
  air_local_new_use(uses,input);
  return 1;
}

/* complement_pair: one operand is the other's complement. The generated
 * structural fragment proves the pair and decides the fold; the wrapper only
 * materializes the constant. */
static inline int air_local_complement_value(const AirFunction *f, unsigned outer,
                                             uint64_t *folded) {
  unsigned edit=0;
  (void)edit;
#define AIR_INTEGER_COMPLEMENT_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_COMPLEMENT_PAIR
  if (!edit) return 0;
  unsigned word_width=air_int_width(f->v[outer].type);
  *folded=edit==1?0:(word_width==64?UINT64_MAX:(UINT64_C(1)<<word_width)-1);
  return 1;
}

/* (x|y) ^ (x&y) = x^y. Both masked views must be dead so the edit does not
 * strand an observable use; the generated structural fragment proves the
 * common operand pair, the wrapper keeps the deadness guard and the edit. */
static inline int air_local_union_intersection(AirFunction *f, const AirBlock *blk,
                                               AirLocalUses *uses, unsigned outer) {
  AirValue *v=&f->v[outer];
  unsigned pair_a=UINT32_MAX, pair_b=UINT32_MAX;
  (void)pair_a; (void)pair_b;
#define AIR_INTEGER_UNION_INTERSECTION_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_UNION_INTERSECTION_PAIR
  if (pair_a == UINT32_MAX) return 0;
  if (!air_local_only_user(uses,f,blk,v->a,outer) ||
      !air_local_only_user(uses,f,blk,v->b,outer)) return 0;
  if (pair_a == pair_b) air_local_imm(v,0);
  else { v->op=AIR_XOR; v->a=pair_a; v->b=pair_b; v->aux=0; }
  air_local_new_use(uses,pair_a); air_local_new_use(uses,pair_b);
  return 1;
}

/* xor_rhs_pair: (x ^ y) ^ y = x. The generated structural fragment proves the
 * pair and returns the surviving value id; the wrapper owns the edit and the
 * inner XOR keeps every other user. */
static inline unsigned air_local_nested_xor(const AirFunction *f, unsigned outer) {
  unsigned source=UINT32_MAX;
  (void)source;
#define AIR_INTEGER_XOR_RHS_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_XOR_RHS_PAIR
  return source;
}

/* Absorption: the inner view already contains the surviving operand. The
 * generated structural fragment proves it and returns the survivor id; only
 * the outer result is replaced, so the inner value keeps its exact value. */
static inline unsigned air_local_absorbed(const AirFunction *f, unsigned outer) {
  unsigned survivor=UINT32_MAX;
  (void)survivor;
#define AIR_INTEGER_CONTAINS_OPERAND
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_CONTAINS_OPERAND
  return survivor;
}

/* Proof primitives for the structural lattice fragments, which read AIR
 * value operands but never edit. Shared operand pairs must be binary bitwise
 * values of one integer type; a complement is BNOT(x) or x XOR the width
 * mask. */
static inline int air_local_shared_pair(const AirFunction *f, unsigned p,
                                        unsigned q, unsigned *x, unsigned *y) {
  const AirValue *a=&f->v[p], *b=&f->v[q];
  if (a->type!=b->type || !air_int_width(a->type)) return 0;
  if (a->a==b->a && a->b==b->b) { *x=a->a; *y=a->b; }
  else if (a->a==b->b && a->b==b->a) { *x=a->a; *y=a->b; }
  else return 0;
  return f->v[*x].type==a->type && f->v[*y].type==a->type;
}

static inline int air_local_is_complement(const AirFunction *f, unsigned id,
                                          unsigned other, uint64_t all) {
  const AirValue *v=&f->v[id];
  if (v->type!=f->v[other].type) return 0;
  if (v->op==AIR_BNOT) return v->a==other;
  if (v->op!=AIR_XOR) return 0;
  unsigned constant;
  if (v->a==other) constant=v->b;
  else if (v->b==other) constant=v->a;
  else return 0;
  const AirValue *c=&f->v[constant];
  return c->type==v->type && c->op==AIR_IMM && (c->imm&all)==all;
}

/* (x ^ y) | x -> x | y: the outer OR takes the XOR's other operand. */
static inline unsigned air_local_or_xor(AirFunction *f, AirLocalUses *uses,
                                        unsigned outer) {
  unsigned other=UINT32_MAX;
  unsigned shared=f->v[outer].a;
  if (f->v[shared].op==AIR_XOR) shared=f->v[outer].b;
  (void)other;
#define AIR_INTEGER_OR_XOR_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_OR_XOR_PAIR
  if (other==UINT32_MAX) return UINT32_MAX;
  AirValue *v=&f->v[outer];
  v->a=shared; v->b=other;
  air_local_new_use(uses,shared); air_local_new_use(uses,other);
  return outer;
}

/* (x | y) & ~(x ^ y) -> x & y. */
static inline unsigned air_local_and_not_xor(AirFunction *f, AirLocalUses *uses,
                                             unsigned outer) {
  unsigned first=UINT32_MAX, second=UINT32_MAX;
  (void)first; (void)second;
#define AIR_INTEGER_AND_NOT_XOR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_AND_NOT_XOR
  if (first==UINT32_MAX) return UINT32_MAX;
  AirValue *v=&f->v[outer];
  v->op=AIR_AND; v->a=first; v->b=second;
  air_local_new_use(uses,first); air_local_new_use(uses,second);
  return outer;
}

/* (x | y) | (x & y) -> x | y and (x | y) | (x ^ y) -> x | y. */
static inline unsigned air_local_or_decomposed(AirFunction *f, AirLocalUses *uses,
                                               unsigned outer) {
  unsigned kept=UINT32_MAX;
  (void)kept;
#define AIR_INTEGER_OR_DECOMPOSED
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_OR_DECOMPOSED
  (void)f; (void)uses; (void)outer;
  return kept;
}

/* (x ^ y) ^ (x | y) -> x & y. */
static inline unsigned air_local_xor_xor_or(AirFunction *f, AirLocalUses *uses,
                                            unsigned outer) {
  unsigned first=UINT32_MAX, second=UINT32_MAX;
  (void)first; (void)second;
#define AIR_INTEGER_XOR_XOR_OR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_XOR_XOR_OR
  if (first==UINT32_MAX) return UINT32_MAX;
  AirValue *v=&f->v[outer];
  v->op=AIR_AND; v->a=first; v->b=second;
  air_local_new_use(uses,first); air_local_new_use(uses,second);
  return outer;
}

/* (x & y) | (x ^ y) -> x | y. */
static inline unsigned air_local_or_and_xor(AirFunction *f, AirLocalUses *uses,
                                            unsigned outer) {
  unsigned first=UINT32_MAX, second=UINT32_MAX;
  (void)first; (void)second;
#define AIR_INTEGER_OR_AND_XOR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_OR_AND_XOR
  if (first==UINT32_MAX) return UINT32_MAX;
  AirValue *v=&f->v[outer];
  v->op=AIR_OR; v->a=first; v->b=second;
  air_local_new_use(uses,first); air_local_new_use(uses,second);
  return outer;
}

/* (x & y) ^ (x ^ y) -> x | y. */
static inline unsigned air_local_xor_and_xor(AirFunction *f, AirLocalUses *uses,
                                             unsigned outer) {
  unsigned first=UINT32_MAX, second=UINT32_MAX;
  (void)first; (void)second;
#define AIR_INTEGER_XOR_AND_XOR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_XOR_AND_XOR
  if (first==UINT32_MAX) return UINT32_MAX;
  AirValue *v=&f->v[outer];
  v->op=AIR_OR; v->a=first; v->b=second;
  air_local_new_use(uses,first); air_local_new_use(uses,second);
  return outer;
}

/* (a & ~b) | (a ^ b) -> a ^ b: the XOR operand is already the result. */
static inline unsigned air_local_or_and_not_xor(const AirFunction *f, unsigned outer) {
  unsigned kept=UINT32_MAX;
  (void)kept;
#define AIR_INTEGER_OR_AND_NOT_XOR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_OR_AND_NOT_XOR
  return kept;
}

/* ((x >> c) & m) << c -> x & (m << c). The mask immediate slot is reused
 * only when no other value observes it or the AND it feeds. */
static inline unsigned air_local_bitfield_extract(AirFunction *f, const AirBlock *blk,
                                                  AirLocalUses *uses, unsigned outer) {
  unsigned source=UINT32_MAX, slot=UINT32_MAX;
  uint64_t new_mask=0;
  (void)source; (void)slot; (void)new_mask;
#define AIR_INTEGER_BITFIELD_EXTRACT
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_BITFIELD_EXTRACT
  if (source==UINT32_MAX) return UINT32_MAX;
  unsigned masked=f->v[outer].a;
  if (f->v[masked].op!=AIR_AND) masked=f->v[outer].b;
  if (!air_local_only_user(uses,f,blk,slot,masked) ||
      !air_local_only_user(uses,f,blk,masked,outer))
    return UINT32_MAX;
  air_local_imm(&f->v[slot],new_mask);
  AirValue *v=&f->v[outer];
  v->op=AIR_AND; v->a=source; v->b=slot;
  air_local_new_use(uses,source);
  return outer;
}

/* Generated scalar proofs consumed by the block-local pass. Each wrapper
 * defines exactly one section macro, so rewrite_expr.inc stays the single
 * implementation and the section is no longer compiled out. */
static inline int air_local_double_neg(unsigned width) {
  (void)width;
#define AIR_INTEGER_DOUBLE_NEG
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_DOUBLE_NEG
  return 0;
}

static inline int air_local_double_not(unsigned width) {
  (void)width;
#define AIR_INTEGER_DOUBLE_NOT
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_DOUBLE_NOT
  return 0;
}

static inline int air_local_redundant_zext(unsigned width, unsigned inner_bytes,
                                           unsigned outer_bytes) {
  (void)width; (void)inner_bytes; (void)outer_bytes;
#define AIR_INTEGER_REDUNDANT_ZEXT
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_REDUNDANT_ZEXT
  return 0;
}

static inline int air_local_redundant_sext(unsigned width, unsigned inner_bytes,
                                           unsigned outer_bytes) {
  (void)width; (void)inner_bytes; (void)outer_bytes;
#define AIR_INTEGER_REDUNDANT_SEXT
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_REDUNDANT_SEXT
  return 0;
}

static inline int air_local_combine_shl(unsigned width, unsigned first,
                                        unsigned second, unsigned *total) {
  (void)width; (void)first; (void)second; (void)total;
#define AIR_INTEGER_COMBINE_SHL
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_COMBINE_SHL
  return 0;
}

static inline int air_local_combine_shr(unsigned width, unsigned first,
                                        unsigned second, unsigned *total) {
  (void)width; (void)first; (void)second; (void)total;
#define AIR_INTEGER_COMBINE_SHR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_COMBINE_SHR
  return 0;
}

static inline int air_local_combine_sar(unsigned width, unsigned first,
                                        unsigned second, unsigned *total) {
  (void)width; (void)first; (void)second; (void)total;
#define AIR_INTEGER_COMBINE_SAR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_COMBINE_SAR
  return 0;
}

static inline int air_local_udiv_pow2(unsigned width, uint64_t divisor,
                                      unsigned *count) {
  (void)width; (void)divisor; (void)count;
#define AIR_INTEGER_UDIV_POW2
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_UDIV_POW2
  return 0;
}

static inline int air_local_umod_pow2(unsigned width, uint64_t divisor,
                                      uint64_t *mask) {
  (void)width; (void)divisor; (void)mask;
#define AIR_INTEGER_UMOD_POW2
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_UMOD_POW2
  return 0;
}

static inline int air_local_self_compare(unsigned width, AirCc cc, unsigned lhs,
                                         unsigned rhs, uint64_t *result) {
  (void)width; (void)cc; (void)lhs; (void)rhs; (void)result;
#define AIR_INTEGER_SELF_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SELF_COMPARE
  return 0;
}

static inline int air_local_bit_select(unsigned width, uint64_t mask) {
  (void)width; (void)mask;
#define AIR_INTEGER_BIT_SELECT_MASK
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_BIT_SELECT_MASK
  return 0;
}

static inline int air_local_demorgan_and(unsigned width) {
  (void)width;
#define AIR_INTEGER_DEMORGAN_AND
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_DEMORGAN_AND
  return 0;
}

static inline int air_local_demorgan_or(unsigned width) {
  (void)width;
#define AIR_INTEGER_DEMORGAN_OR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_DEMORGAN_OR
  return 0;
}

static inline int air_local_sign_bit_zero_predicate(unsigned width, AirCc cc,
                                                    uint64_t mask, uint64_t literal,
                                                    AirCc *normalized) {
  (void)width; (void)cc; (void)mask; (void)literal; (void)normalized;
#define AIR_INTEGER_SIGN_BIT_ZERO_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SIGN_BIT_ZERO_COMPARE
  return 0;
}

static inline int air_local_fold_sign_bit_zero(AirFunction *f, const AirBlock *blk,
                                              AirLocalUses *uses, unsigned i) {
  AirValue *cmp=&f->v[i];
  const AirValue *word=&f->v[cmp->a], *zero=&f->v[cmp->b];
  /* Zero has the same 64-bit carrier in signed and unsigned AIR; C
   * lowering may elide an integral cast and expose a signed zero here. */
  if (cmp->a<blk->start || air_int_width(zero->type)!=64 || !air_local_can_combine(f,uses)) return 0;
  unsigned operand=word->a, mask=word->b;
  if (f->v[operand].op==AIR_IMM) { unsigned t=operand; operand=mask; mask=t; }
  const AirValue *m=&f->v[mask], *x=&f->v[operand];
  AirCc normalized;
  if (m->op!=AIR_IMM || m->type!=word->type || x->type!=word->type ||
      !air_local_sign_bit_zero_predicate(air_int_width(word->type), (AirCc)cmp->aux,
                                         m->imm, zero->imm, &normalized) ||
      !air_local_only_user(uses,f,blk,cmp->a,i))
    return 0;

  /* Bypass the now-dead AND. Do not edit the source or either literal;
   * the already-evaluated operand may come from an effectful read. */
  cmp->a=operand;
  cmp->aux=normalized;
  air_local_new_use(uses,operand);
  return 1;
}

static inline int air_local_zero32_bit_shift(unsigned width, AirCc cc,
                                             unsigned extent, uint64_t mask,
                                             uint64_t literal, unsigned *count) {
  (void)width; (void)cc; (void)extent; (void)mask; (void)literal; (void)count;
#define AIR_INTEGER_ZERO32_BIT_SHIFT
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ZERO32_BIT_SHIFT
  return 0;
}

/* NaR is the minimum posit encoding, so a signed comparison against it is
 * decided. The adapter never sees AIR_FCMP: IEEE NaN is unordered. */
static inline int air_local_nar_compare(unsigned width, AirCc cc, uint64_t literal,
                                        uint64_t *result) {
  (void)width; (void)cc; (void)literal; (void)result;
#define AIR_POSIT_NAR_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_POSIT_NAR_COMPARE
  return 0;
}

static inline int air_local_fold_zero32_bit(AirFunction *f, const AirBlock *blk,
                                            AirLocalUses *uses, unsigned i) {
  AirValue *cmp=&f->v[i], *word=&f->v[cmp->a];
  const AirValue *zero=&f->v[cmp->b];
  /* Keep the native masked-branch fusion opportunities. */
  if (blk->exit==AIR_JNZ || cmp->a<blk->start || air_int_width(zero->type)!=64 ||
      !air_local_can_combine(f,uses)) return 0;
  unsigned operand=word->a, mask=word->b;
  if (f->v[operand].op==AIR_IMM) { unsigned t=operand; operand=mask; mask=t; }
  const AirValue *m=&f->v[mask], *x=&f->v[operand];
  unsigned count;
  if (x->op!=AIR_ZEXT || m->op!=AIR_IMM || m->type!=word->type || x->type!=word->type ||
      cmp->type!=word->type ||
      !air_local_zero32_bit_shift(air_int_width(word->type),(AirCc)cmp->aux,
                                  (unsigned)x->aux,m->imm,zero->imm,&count) ||
      !air_local_only_user(uses,f,blk,cmp->a,i))
    return 0;

  /* The 32-bit range comes only from the actual ZEXT, not from the
   * mask. Reuse the now-dead AND's slot for the proven shift count. */
  unsigned slot=cmp->a;
  air_local_imm(word,count);
  word->a=word->b=0;
  cmp->op=AIR_SHR;
  cmp->a=operand;
  cmp->b=slot;
  cmp->aux=0;
  air_local_new_use(uses,operand);
  return 1;
}

static inline uint8_t air_gf2_mat_vec(uint64_t mat, uint8_t v) {
  uint8_t out = 0;
  for (unsigned j = 0; j < 8u; j++) {
    uint8_t p = (uint8_t)(v & (uint8_t)(mat >> (8u * j)));
    p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
    out |= (uint8_t)((p & 1u) << (7u - j));
  }
  return out;
}

static inline uint64_t air_gf2_mat_mul(uint64_t m2, uint64_t m1) {
  /* Compose (m2 * m1) in Intel GF2P8AFFINEQB row order (byte j -> out bit 7-j). */
  uint64_t res = 0;
  for (unsigned j = 0; j < 8u; j++) {
    uint8_t r2 = (uint8_t)(m2 >> (8u * j));
    uint8_t row = 0;
    for (unsigned k = 0; k < 8u; k++) {
      if (r2 & (1u << (7u - k)))
        row ^= (uint8_t)(m1 >> (8u * k));
    }
    res |= (uint64_t)row << (8u * j);
  }
  return res;
}

static inline int air_local_match_byte_swap_arm(const AirFunction *f, unsigned id,
                                                int is_shl, unsigned *x_out,
                                                unsigned *sh_out, uint64_t *mask_out) {
  const AirValue *v = &f->v[id];
  AirOp sop = is_shl ? AIR_SHL : AIR_SHR;
  if (v->op == sop && f->v[v->b].op == AIR_IMM) {
    uint64_t sh = f->v[v->b].imm;
    if (sh == 1u || sh == 2u || sh == 4u) {
      const AirValue *av = &f->v[v->a];
      if (av->op == AIR_AND) {
        if (f->v[av->b].op == AIR_IMM) {
          *x_out = av->a; *sh_out = (unsigned)sh; *mask_out = f->v[av->b].imm;
          return 1;
        }
        if (f->v[av->a].op == AIR_IMM) {
          *x_out = av->b; *sh_out = (unsigned)sh; *mask_out = f->v[av->a].imm;
          return 1;
        }
      }
    }
  }
  if (v->op == AIR_AND) {
    unsigned s_id = v->a, m_id = v->b;
    if (f->v[s_id].op == AIR_IMM) { unsigned t = s_id; s_id = m_id; m_id = t; }
    if (f->v[m_id].op == AIR_IMM && f->v[s_id].op == sop &&
        f->v[f->v[s_id].b].op == AIR_IMM) {
      uint64_t sh = f->v[f->v[s_id].b].imm;
      if (sh == 1u || sh == 2u || sh == 4u) {
        uint64_t pm = f->v[m_id].imm;
        *x_out = f->v[s_id].a; *sh_out = (unsigned)sh;
        *mask_out = is_shl ? (pm >> sh) : (pm << sh);
        return 1;
      }
    }
  }
  return 0;
}

static inline int air_local_try_gf2_affine(AirFunction *f, const AirBlock *blk,
                                           AirLocalUses *uses, unsigned i) {
  if (!(f->target_features & AIR_FEATURE_X64_GFNI)) return 0;
  AirValue *v = &f->v[i];
  if (air_int_width(v->type) != 64) return 0;
  if (v->op == AIR_BNOT && f->v[v->a].op == AIR_GF2P8AFFINE) {
    const AirValue *g = &f->v[v->a];
    v->op = AIR_GF2P8AFFINE;
    v->a = g->a;
    v->b = g->b;
    v->imm = (g->imm ^ 0xffu) & 0xffu;
    air_local_new_use(uses, v->a);
    air_local_new_use(uses, v->b);
    return 1;
  }
  if (v->op == AIR_XOR) {
    unsigned gid = v->a, kid = v->b;
    if (f->v[gid].op != AIR_GF2P8AFFINE) { unsigned t = gid; gid = kid; kid = t; }
    if (f->v[gid].op == AIR_GF2P8AFFINE && f->v[kid].op == AIR_IMM) {
      uint64_t k = f->v[kid].imm;
      uint8_t b = (uint8_t)(k & 0xffu);
      if (k == (uint64_t)b * UINT64_C(0x0101010101010101)) {
        const AirValue *g = &f->v[gid];
        v->op = AIR_GF2P8AFFINE;
        v->a = g->a;
        v->b = g->b;
        v->imm = (g->imm ^ b) & 0xffu;
        air_local_new_use(uses, v->a);
        air_local_new_use(uses, v->b);
        return 1;
      }
    }
  }
  if (v->op == AIR_GF2P8AFFINE && f->v[v->a].op == AIR_GF2P8AFFINE &&
      f->v[v->b].op == AIR_IMM && f->v[f->v[v->a].b].op == AIR_IMM &&
      air_local_only_user(uses, f, blk, v->b, i)) {
    const AirValue *g1 = &f->v[v->a];
    uint64_t m1 = f->v[g1->b].imm, m2 = f->v[v->b].imm;
    f->v[v->b].imm = air_gf2_mat_mul(m2, m1);
    v->a = g1->a;
    v->imm = (air_gf2_mat_vec(m2, (uint8_t)(g1->imm & 0xffu)) ^ (uint8_t)(v->imm & 0xffu)) & 0xffu;
    air_local_new_use(uses, v->a);
    return 1;
  }
  if (v->op == AIR_OR && air_local_only_user(uses, f, blk, v->a, i)) {
    unsigned xl = 0, xr = 0, shl = 0, shr = 0;
    uint64_t ml = 0, mr = 0;
    int ok = (air_local_match_byte_swap_arm(f, v->a, 1, &xl, &shl, &ml) &&
              air_local_match_byte_swap_arm(f, v->b, 0, &xr, &shr, &mr)) ||
             (air_local_match_byte_swap_arm(f, v->b, 1, &xl, &shl, &ml) &&
              air_local_match_byte_swap_arm(f, v->a, 0, &xr, &shr, &mr));
    if (ok && xl == xr && shl == shr) {
      uint64_t mat = 0;
      if (shl == 1u && ml == UINT64_C(0x5555555555555555) && mr == UINT64_C(0xaaaaaaaaaaaaaaaa))
        mat = UINT64_C(0x0201080420108040);
      else if (shl == 2u && ml == UINT64_C(0x3333333333333333) && mr == UINT64_C(0xcccccccccccccccc))
        mat = UINT64_C(0x0408010240801020);
      else if (shl == 4u && ml == UINT64_C(0x0f0f0f0f0f0f0f0f) && mr == UINT64_C(0xf0f0f0f0f0f0f0f0))
        mat = UINT64_C(0x1020408001020408);
      if (mat) {
        uint8_t c = 0;
        if (f->v[xl].op == AIR_GF2P8AFFINE && f->v[f->v[xl].b].op == AIR_IMM) {
          const AirValue *g1 = &f->v[xl];
          c = air_gf2_mat_vec(mat, (uint8_t)(g1->imm & 0xffu));
          mat = air_gf2_mat_mul(mat, f->v[g1->b].imm);
          xl = g1->a;
        }
        unsigned mat_slot = v->a;
        f->v[mat_slot] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = mat};
        v->op = AIR_GF2P8AFFINE;
        v->a = xl;
        v->b = mat_slot;
        v->aux = 0;
        v->imm = c;
        air_local_new_use(uses, v->a);
        return 1;
      }
    }
  }
  return 0;
}

static inline unsigned air_local_combine(AirFunction *f, const AirBlock *blk,
                                         AirLocalUses *uses, unsigned i) {
  AirValue *v=&f->v[i];
  AirOp op=v->op;
  if (op==AIR_UDIV) {
    air_local_fold_selected_udiv(f,blk,uses,i);
    AirValue *rhs=&f->v[v->b];
    if (rhs->op==AIR_IMM && air_is_identity_rhs(AIR_UDIV,v->type,rhs->imm)) return v->a;
    /* Unsigned division by a power of two is a logical shift. A shared
     * literal is rewritten once for every use when they are all the same
     * operation (see air_local_imm_users_are). */
    unsigned width=air_int_width(v->type);
    if (v->a!=v->b && !air_int_signed(v->type) && width && rhs->op==AIR_IMM) {
      unsigned count=0;
      if (air_local_udiv_pow2(width,rhs->imm,&count)) {
        if (air_local_only_user(uses,f,blk,v->b,i)) {
          rhs->imm=count;
          v->op=AIR_SHR;
        } else if (air_local_imm_users_are(f,v->b,AIR_UDIV,v->type)) {
          rhs->imm=count;
          air_local_rewrite_imm_users(f,v->b,AIR_UDIV,AIR_SHR);
        }
      }
    }
    return i;
  }
  if (op==AIR_MUL) {
    /* Try the 0/1 product first; an ordinary multiply still reaches the
     * min/max pair and the remaining shared rules below. */
    air_local_zero_one_multiply(f,i);
    if (v->op!=AIR_MUL) return i;
  }
  if (op==AIR_SELECT) {
    const AirValue *c=&f->v[v->a], *yes=&f->v[v->b], *no=&f->v[v->c];
    if (air_is_float_type(v->type)) return i;
    if (yes->type!=v->type || no->type!=v->type) return i;
    if (v->b==v->c) return v->b;
    if (c->op==AIR_IMM && !air_is_float_type(c->type))
      return c->imm?v->b:v->c;
    if (yes->op==AIR_IMM && no->op==AIR_IMM && !air_is_float_type(c->type) &&
        air_local_select_zero_one(air_int_width(v->type),yes->imm,no->imm)) {
      unsigned condition=v->a;
      v->op=AIR_ZERO; v->a=condition; v->b=v->c=0; v->aux=0;
      return i;
    }
    if (yes->op==AIR_SELECT && yes->a==v->a && f->v[yes->b].type==v->type) {
      v->b=yes->b;
      air_local_new_use(uses,v->b);
    }
    if (no->op==AIR_SELECT && no->a==v->a && f->v[no->c].type==v->type) {
      v->c=no->c;
      air_local_new_use(uses,v->c);
    }
    if (v->b==v->c) return v->b;
    yes=&f->v[v->b]; no=&f->v[v->c];
    if (air_is_boolean(c) && c->type==v->type && yes->op==AIR_IMM &&
        no->op==AIR_IMM && yes->imm==1 && !no->imm) return v->a;
    if (yes->op==AIR_IMM && no->op==AIR_IMM) {
      unsigned z=air_local_zero_one_valued(f,v->a);
      if (z!=UINT32_MAX && f->v[z].type==v->type &&
          air_local_select_zero_one_class(air_int_width(v->type),yes->imm,no->imm))
        return z;
    }
    if (!air_is_boolean(c) && !air_is_float_type(c->type) &&
        yes->op==AIR_IMM && no->op==AIR_IMM) {
      AirCc normalized;
      if (air_local_select_one_zero(air_int_width(v->type),yes->imm,no->imm,
                                    &normalized)) {
        unsigned condition=v->a, zero_arm=v->c;
        v->op=AIR_ICMP; v->aux=normalized; v->a=condition; v->b=zero_arm; v->c=0;
        return i;
      }
    }
    unsigned kept=air_local_minmax_absorb(f,i);
    if (kept!=UINT32_MAX) return kept;
    unsigned survivor=air_local_minmax_bound(f,i);
    if (survivor!=UINT32_MAX) return survivor;
    return air_local_fold_bounds(f, i);
  }

  /* Arm-swapped selects under one shared condition are a min/max pair; a
   * commutative operation over the pair reduces to its two inputs. The
   * selector itself is never inspected, so any already-evaluated condition
   * (and any signedness) is admitted. */
  if (op==AIR_ADD && air_local_minmax_neg_sum(f,i)) return i;
  if ((op==AIR_ADD || op==AIR_MUL || op==AIR_AND || op==AIR_OR ||
       op==AIR_XOR || op==AIR_ICMP) && air_local_minmax_pair(f,uses,i)) return i;
  if (op==AIR_ICMP && air_local_select_neg_zero(f,uses,i)) return i;
  if (op==AIR_ICMP && air_local_minmax_order(f,uses,i)) return i;

  if (op!=AIR_ADD && op!=AIR_SUB && op!=AIR_AND && op!=AIR_OR && op!=AIR_XOR &&
      op!=AIR_ICMP && op!=AIR_SHL && op!=AIR_SHR && op!=AIR_SAR &&
      op!=AIR_UMOD && op!=AIR_SMOD && op!=AIR_UMULHI) return i;
  AirValue *a=&f->v[v->a], *b=&f->v[v->b];
  if (air_is_float_type(v->type) || air_is_float_type(a->type) ||
      air_is_float_type(b->type)) return i;
  if (op==AIR_SUB) {
    if (air_local_one_minus_zero_one_rule(f,i)) return i;
    if (air_local_zero_one_or_sum(f,uses,i)) return i;
  }

  if (op==AIR_UMOD) {
    /* Unsigned remainder by a power of two is a mask; remainder by one is
     * zero and stays with the generic zero-RHS check below. */
    unsigned width=air_int_width(v->type);
    if (v->a!=v->b && !air_int_signed(v->type) && width && b->op==AIR_IMM) {
      uint64_t mask=0;
      if (air_local_umod_pow2(width,b->imm,&mask)) {
        if (air_local_only_user(uses,f,blk,v->b,i)) {
          b->imm=mask;
          v->op=AIR_AND;
          return i;
        }
        if (air_local_imm_users_are(f,v->b,AIR_UMOD,v->type)) {
          b->imm=mask;
          air_local_rewrite_imm_users(f,v->b,AIR_UMOD,AIR_AND);
          return i;
        }
      }
    }
    if (b->op==AIR_IMM && air_is_zero_rhs(AIR_UMOD,b->imm)) {
      air_local_imm(v,0);
    }
    return i;
  }
  if (op==AIR_SMOD || op==AIR_UMULHI) {
    /* Remainder by one and the high half of a multiply by zero/one are
     * zero. Other divisors keep their existing lowering. */
    if (b->op==AIR_IMM && air_is_zero_rhs(op,b->imm)) air_local_imm(v,0);
    return i;
  }

  if ((op==AIR_ADD || op==AIR_AND || op==AIR_OR || op==AIR_XOR) &&
      a->op==AIR_IMM && (b->op==op || (op==AIR_ADD && b->op==AIR_SUB))) {
    unsigned t=v->a; v->a=v->b; v->b=t; a=&f->v[v->a]; b=&f->v[v->b];
  }
  if (op==AIR_ICMP) {
    if (a->op==AIR_IMM && b->op!=AIR_IMM) {
      unsigned t=v->a; v->a=v->b; v->b=t;
      a=&f->v[v->a]; b=&f->v[v->b];
      v->aux=(int)air_local_cc_swapped((AirCc)v->aux);
    }
    if (v->a==v->b) {
      /* Reflexivity decides every integer predicate on one value. */
      uint64_t result=0;
      if (air_local_self_compare(air_int_width(v->type),(AirCc)v->aux,
                                 v->a,v->b,&result)) {
        air_local_imm(v,result);
        return i;
      }
    }
    if (b->op!=AIR_IMM) {
      unsigned x,y;
      if (air_local_equal_inputs(f,v,&x,&y)) {
        if (x==y) air_local_imm(v,v->aux==AIR_CC_EQ);
        else {
          v->a=x; v->b=y;
          air_local_new_use(uses,x); air_local_new_use(uses,y);
        }
      }
      return i;
    }
    uint64_t c=b->imm;
    /* A sign-extended 32-bit value keeps signed order, so the compare can
     * be judged at its source width; the upper half of the NaR literal is
     * then just the extension. Zero extension does not preserve order. */
    unsigned nar_width=air_int_width(a->type);
    uint64_t nar_literal=c;
    if (nar_width==64 && a->op==AIR_SEXT && a->aux==4 && (c>>32)==UINT32_MAX) {
      nar_width=32;
      nar_literal=(uint32_t)c;
    }
    uint64_t nar;
    if (air_local_nar_compare(nar_width, (AirCc)v->aux, nar_literal, &nar)) {
      air_local_imm(v,nar);
      return i;
    }
    if (v->aux<=AIR_CC_NE && c==0 && (a->op==AIR_SUB || a->op==AIR_XOR) &&
        air_int_width(a->type)==64 && air_int_width(f->v[a->a].type)==64 &&
        air_int_width(f->v[a->b].type)==64) {
      v->a=a->a; v->b=a->b;
      air_local_new_use(uses,v->a); air_local_new_use(uses,v->b);
      return i;
    }
    /* Negation and complement are bijections for equality. Move the
     * comparison through them instead of keeping the extra operation. */
    if (b->op==AIR_IMM && v->aux<=AIR_CC_NE && a->type==b->type &&
        f->v[a->a].type==a->type) {
      uint64_t adjusted=0;
      int proved = a->op==AIR_NEG
          ? air_local_negate_literal_compare(air_int_width(a->type),(AirCc)v->aux,
                                             b->imm,&adjusted)
          : a->op==AIR_BNOT
          ? air_local_not_zero_compare(air_int_width(a->type),(AirCc)v->aux,
                                       b->imm,&adjusted)
          : 0;
      if (proved) {
        unsigned slot=UINT32_MAX;
        if (air_local_only_user(uses,f,blk,v->a,i)) slot=v->a;
        else if (air_local_only_user(uses,f,blk,v->b,i)) slot=v->b;
        if (slot!=UINT32_MAX) {
          AirType ty=a->type;
          unsigned x=a->a;
          f->v[slot]=(AirValue){.op=AIR_IMM,.type=ty,.imm=adjusted,
                                .line=f->v[slot].line};
          v->a=x; v->b=slot;
          air_local_new_use(uses,x);
          return i;
        }
      }
    }
    if (a->op==AIR_XOR && (v->aux==AIR_CC_EQ || v->aux==AIR_CC_NE) &&
        v->a>=blk->start && a->type==b->type) {
      unsigned in=a->a, lit=a->b;
      if (f->v[in].op==AIR_IMM) { unsigned t=in; in=lit; lit=t; }
      uint64_t adjusted;
      if (f->v[in].op!=AIR_IMM && f->v[lit].op==AIR_IMM &&
          f->v[in].type==a->type && f->v[lit].type==a->type &&
          air_local_xor_literal_compare(air_int_width(a->type), (AirCc)v->aux,
                                        f->v[lit].imm, c, &adjusted) &&
          air_local_only_user(uses,f,blk,v->a,i)) {
        /* Recycle only the dead scalar XOR's definition. Its input, any
         * effect of producing it and the original literals stay intact. */
        unsigned slot=v->a;
        air_local_imm(a,adjusted);
        a->a=a->b=0;
        v->a=in; v->b=slot;
        air_local_new_use(uses,in);
        return i;
      }
    }
    /* A 0/1 producer compared EQ with one is the producer itself. */
    if (b->op==AIR_IMM && air_is_boolean(a) && a->type==v->type &&
        air_local_boolean_one_predicate(air_int_width(v->type),(AirCc)v->aux,b->imm))
      return v->a;
    /* The general 0/1 class: z == 1 or z != 0 is z; z == 0 or z != 1 is !z. */
    if (b->op==AIR_IMM) {
      unsigned zero_one=air_local_zero_one_valued(f,v->a);
      if (zero_one!=UINT32_MAX) {
        if (f->v[zero_one].type==v->type &&
            air_local_zero_one_is_one((AirCc)v->aux,b->imm))
          return zero_one;
        if (air_local_zero_one_is_not_one((AirCc)v->aux,b->imm)) {
          v->op=AIR_ZERO; v->a=zero_one; v->b=0; v->aux=0;
          return i;
        }
      }
    }
    /* z + 1 is 1 or 2, so a compare with those literals decides z. The ADD
     * must be at least two bits wide or 1 + 1 would wrap. */
    if (b->op==AIR_IMM && a->op==AIR_ADD) {
      unsigned x=a->a, one=a->b;
      if (f->v[x].op==AIR_IMM) { unsigned t=x; x=one; one=t; }
      if (f->v[one].op==AIR_IMM && f->v[one].imm==1 &&
          f->v[x].type==a->type && air_int_width(a->type)>=2) {
        unsigned z=air_local_zero_one_valued(f,x);
        if (z!=UINT32_MAX) {
          unsigned width=air_int_width(a->type);
          if (f->v[z].type==v->type &&
              air_local_add_one_compare_keep(width,(AirCc)v->aux,b->imm))
            return z;
          if (air_local_add_one_compare_negate(width,(AirCc)v->aux,b->imm)) {
            v->op=AIR_ZERO; v->a=z; v->b=0; v->aux=0;
            return i;
          }
        }
      }
    }
    AirLocalBits k=air_local_bits(f,a);
    unsigned cmp_w=air_int_width(a->type);
    uint64_t cu=cmp_w==32?(c&UINT32_MAX):c;
    int eq=v->aux==AIR_CC_EQ, ne=v->aux==AIR_CC_NE;
    if ((eq || ne) && ((cu&k.zero) || (~cu&k.one))) {
      air_local_imm(v,ne);
      return i;
    }
    if (k.zero || k.one) {
      uint64_t lo=k.one, hi=~k.zero;
      switch (v->aux) {
      case AIR_CC_ULT:
        if (hi<cu || lo>=cu) air_local_imm(v,hi<cu);
        break;
      case AIR_CC_ULE:
        if (hi<=cu || lo>cu) air_local_imm(v,hi<=cu);
        break;
      case AIR_CC_UGT:
        if (lo>cu || hi<=cu) air_local_imm(v,lo>cu);
        break;
      case AIR_CC_UGE:
        if (lo>=cu || hi<cu) air_local_imm(v,lo>=cu);
        break;
      default: break;
      }
      /* The same unsigned interval decides signed order when it does not
       * straddle the sign boundary. Interpret the width's bits as two's
       * complement; the constant uses the same width. */
      unsigned width=air_int_width(a->type);
      if (v->op==AIR_ICMP && width && v->aux>=AIR_CC_SLT && v->aux<=AIR_CC_SGE) {
        uint64_t wmask=width==64?UINT64_MAX:(UINT64_C(1)<<width)-1;
        uint64_t ulo=lo&wmask, uhi=hi&wmask, sign=UINT64_C(1)<<(width-1);
        int64_t cs=(int64_t)(c<<(64-width))>>(64-width);
        int have=(ulo<sign)==(uhi<sign);
        int64_t slo=0, shi=0;
        if (have) {
          slo=(int64_t)(ulo|(uhi<sign?0:~wmask));
          shi=(int64_t)(uhi|(uhi<sign?0:~wmask));
        }
        switch (v->aux) {
        case AIR_CC_SLT: if (have && (shi<cs || slo>=cs)) air_local_imm(v,shi<cs); break;
        case AIR_CC_SLE: if (have && (shi<=cs || slo>cs)) air_local_imm(v,shi<=cs); break;
        case AIR_CC_SGT: if (have && (slo>cs || shi<=cs)) air_local_imm(v,slo>cs); break;
        case AIR_CC_SGE: if (have && (slo>=cs || shi<cs)) air_local_imm(v,slo>=cs); break;
        default: break;
        }
      }
    }
    if (v->op==AIR_ICMP && (eq || ne) && a->op==AIR_AND &&
        (cu==0 ? (air_local_fold_sign_bit_zero(f,blk,uses,i) ||
                  (ne && air_local_fold_zero32_bit(f,blk,uses,i)))
               : air_local_fold_one_hot_compare(f,blk,uses,i))) return i;
    if (v->op==AIR_ICMP && (eq || ne) && a->op==AIR_AND &&
        air_local_fold_shifted_mask_compare(f,blk,uses,i)) return i;
    /* x & 1 is already 0/1: its NE-zero comparison is the value itself. */
    if ((eq || ne) && a->op==AIR_AND && !cu && a->type==v->type) {
      unsigned x=a->a, mask=a->b;
      if (f->v[x].op==AIR_IMM) { unsigned t=x; x=mask; mask=t; }
      if (f->v[mask].op==AIR_IMM && f->v[mask].type==a->type &&
          air_local_mask_one_nonzero_predicate(air_int_width(a->type),
                                               (AirCc)v->aux,f->v[mask].imm))
        return v->a;
    }
    if (v->op!=AIR_ICMP || !(eq || ne) || a->op!=AIR_AND ||
        air_int_width(a->type)!=64) return i;
    AirValue *mask=&f->v[a->b], *add=&f->v[a->a];
    /* Use the old addition's definition for the new compare constant. */
    if (mask->op==AIR_IMM && mask->imm &&
        !(mask->imm&(mask->imm+1)) && (add->op==AIR_ADD || add->op==AIR_SUB) &&
        air_int_width(add->type)==64 && f->v[add->b].op==AIR_IMM &&
        air_local_only_user(uses,f,blk,v->a,i) &&
        air_local_only_user(uses,f,blk,a->a,v->a)) {
      unsigned old=a->a;
      uint64_t delta=f->v[add->b].imm;
      if (add->op==AIR_SUB) delta=UINT64_C(0)-delta;
      a->a=add->a; v->b=old;
      air_local_new_use(uses,a->a);
      air_local_imm(add,(c-delta)&mask->imm);
      uses->user[old]=(int)i;
    }
    return i;
  }

  if (op==AIR_AND || op==AIR_OR || op==AIR_XOR) {
    uint64_t folded;
    if (air_local_complement_value(f,i,&folded)) { air_local_imm(v,folded); return i; }
    /* De Morgan: (~x) & (~y) = ~(x | y), (~x) | (~y) = ~(x & y). Recycle
     * one private complement as the inner operation, after both inputs. */
    if ((op==AIR_AND || op==AIR_OR) && a->op==AIR_BNOT && b->op==AIR_BNOT &&
        a->type==v->type && b->type==v->type &&
        f->v[a->a].type==v->type && f->v[b->a].type==v->type &&
        air_local_only_user(uses,f,blk,v->a,i) &&
        air_local_only_user(uses,f,blk,v->b,i)) {
      unsigned width=air_int_width(v->type);
      int proved = op==AIR_AND ? air_local_demorgan_and(width)
                               : air_local_demorgan_or(width);
      if (proved) {
        /* The RHS expression can be defined between the two complements.
         * Reusing the LHS complement in that case would create a forward
         * reference. Preserve the old placement whenever it is legal. */
        unsigned lhs=a->a, rhs=b->a;
        unsigned inner=rhs<v->a ? v->a : v->b;
        AirValue *bin=&f->v[inner];
        bin->op = op==AIR_AND ? AIR_OR : AIR_AND;
        bin->a = lhs;
        bin->b = rhs;
        bin->aux = 0;
        v->op = AIR_BNOT;
        v->a = inner;
        v->b = 0;
        air_local_new_use(uses,lhs);
        air_local_new_use(uses,rhs);
        return i;
      }
    }
    /* (x & ~m) | (y & m) is the same blend as (y & m) | (x & ~m). Keep one
     * canonical order so later selection sees a single shape. */
    if (op==AIR_OR && a->op==AIR_AND && b->op==AIR_AND &&
        f->v[a->b].op==AIR_IMM && f->v[b->b].op==AIR_IMM &&
        a->type==v->type && b->type==v->type) {
      unsigned width=air_int_width(v->type);
      uint64_t all=width==64?UINT64_MAX:width?(UINT64_C(1)<<width)-1:0;
      uint64_t lm=f->v[a->b].imm&all, rm=f->v[b->b].imm&all;
      if (width && lm && rm && (lm^rm)==all &&
          air_local_bit_select(width,lm<rm?lm:rm)) {
        if (lm>rm) {
          unsigned t=v->a; v->a=v->b; v->b=t;
          air_local_new_use(uses,v->a);
          air_local_new_use(uses,v->b);
        }
        return i;
      }
    }
    if (air_local_logical_inverse(f, i)) return i;
    /* A 0/1 word XOR 1 is its logical complement. */
    if (op==AIR_XOR && air_int_width(v->type)) {
      unsigned word=v->a, mask=v->b;
      if (f->v[word].op==AIR_IMM) { unsigned t=word; word=mask; mask=t; }
      if (f->v[word].op!=AIR_IMM && air_is_boolean(&f->v[word]) &&
          f->v[word].type==v->type && f->v[mask].op==AIR_IMM &&
          air_local_boolean_xor_mask(air_int_width(v->type),f->v[mask].imm)) {
        v->op=AIR_ZERO; v->a=word; v->b=0; v->aux=0;
        return i;
      }
    }
    /* The general 0/1 class extends the same complement to masked words. */
    if (op==AIR_XOR && air_int_width(v->type)) {
      unsigned word=v->a, mask=v->b;
      if (f->v[word].op==AIR_IMM) { unsigned t=word; word=mask; mask=t; }
      if (f->v[word].op!=AIR_IMM && f->v[mask].op==AIR_IMM &&
          air_local_boolean_xor_mask(air_int_width(v->type),f->v[mask].imm)) {
        unsigned z=air_local_zero_one_valued(f,word);
        if (z!=UINT32_MAX) {
          v->op=AIR_ZERO; v->a=z; v->b=0; v->aux=0;
          return i;
        }
      }
    }
    /* A 0/1 value OR-ed with one is one. */
    if (op==AIR_OR && air_int_width(v->type)) {
      unsigned word=v->a, mask=v->b;
      if (f->v[word].op==AIR_IMM) { unsigned t=word; word=mask; mask=t; }
      if (f->v[word].op!=AIR_IMM && f->v[mask].op==AIR_IMM &&
          air_local_zero_one_or_one_mask(air_int_width(v->type),f->v[mask].imm)) {
        unsigned z=air_local_zero_one_valued(f,word);
        if (z!=UINT32_MAX) {
          air_local_imm(v,1); v->b=0; v->aux=0;
          return i;
        }
      }
    }
    if (op==AIR_AND && air_local_fold_truth_shift_mask(f,blk,uses,i)) return i;
    if (op==AIR_XOR) {
      if (air_local_try_gf2_affine(f,blk,uses,i)) return i;
      unsigned keep=air_local_nested_xor(f,i);
      if (keep!=UINT32_MAX) return keep;
      if (air_local_union_intersection(f,blk,uses,i)) return i;
    }
    if (op==AIR_OR) {
      if (air_local_try_gf2_affine(f,blk,uses,i)) return i;
      unsigned keep=air_local_absorbed(f,i);
      if (keep!=UINT32_MAX) return keep;
    }
    if (op==AIR_AND) {
      unsigned keep=air_local_absorbed(f,i);
      if (keep!=UINT32_MAX) return keep;
    }
    /* Structural XOR/AND/OR lattice identities. Each wrapper's generated
     * proof decides; these guards only avoid the include on other shapes. */
    if (op==AIR_OR && (a->op==AIR_XOR || b->op==AIR_XOR)) {
      unsigned r=air_local_or_xor(f,uses,i);
      if (r!=UINT32_MAX) return r;
    }
    if (op==AIR_OR && ((a->op==AIR_AND && b->op==AIR_XOR) ||
                       (a->op==AIR_XOR && b->op==AIR_AND))) {
      unsigned r=air_local_or_and_xor(f,uses,i);
      if (r!=UINT32_MAX) return r;
    }
    if (op==AIR_OR && (((a->op==AIR_AND || a->op==AIR_XOR) && b->op==AIR_OR) ||
                       ((b->op==AIR_AND || b->op==AIR_XOR) && a->op==AIR_OR))) {
      unsigned r=air_local_or_decomposed(f,uses,i);
      if (r!=UINT32_MAX) return r;
    }
    if (op==AIR_AND && (a->op==AIR_OR || b->op==AIR_OR) &&
        (a->op==AIR_BNOT || b->op==AIR_BNOT ||
         a->op==AIR_XOR || b->op==AIR_XOR)) {
      unsigned r=air_local_and_not_xor(f,uses,i);
      if (r!=UINT32_MAX) return r;
    }
    if (op==AIR_XOR && ((a->op==AIR_XOR && b->op==AIR_OR) ||
                        (a->op==AIR_OR && b->op==AIR_XOR))) {
      unsigned r=air_local_xor_xor_or(f,uses,i);
      if (r!=UINT32_MAX) return r;
    }
    if (op==AIR_XOR && ((a->op==AIR_AND && b->op==AIR_XOR) ||
                        (a->op==AIR_XOR && b->op==AIR_AND))) {
      unsigned r=air_local_xor_and_xor(f,uses,i);
      if (r!=UINT32_MAX) return r;
    }
    if (op==AIR_OR && ((a->op==AIR_AND && b->op==AIR_XOR) ||
                       (a->op==AIR_XOR && b->op==AIR_AND))) {
      unsigned r=air_local_or_and_not_xor(f,i);
      if (r!=UINT32_MAX) return r;
    }
    if (op!=AIR_AND && a->op==AIR_AND && b->op==AIR_AND) {
      if (air_local_fold_common_word_masks(f,blk,uses,i)) return i;
    } else if (op==AIR_OR && (a->op==AIR_AND || b->op==AIR_AND) &&
               air_local_fold_covered_mask(f,blk,uses,i)) return i;
    if (op==AIR_AND && a->op==AIR_ICMP && b->op==AIR_ICMP &&
        (air_local_fold_interval(f,blk,uses,i) ||
         (a->aux==AIR_CC_EQ && b->aux==AIR_CC_EQ &&
          air_local_fold_mask_equalities(f,blk,uses,i)))) return i;
    if (a->op==AIR_ICMP && b->op==AIR_ICMP &&
        a->a==b->a && a->b==b->b &&
        !air_is_float_type(f->v[a->a].type) &&
        !air_is_float_type(f->v[a->b].type)) {
      int fa=air_local_cc_family(a->aux), fb=air_local_cc_family(b->aux);
      if (!fa || !fb || fa==fb) {
        int p=air_local_cc_mask(a->aux), q=air_local_cc_mask(b->aux);
        int m=op==AIR_AND?(p&q):op==AIR_OR?(p|q):(p^q);
        if (!m || m==7) air_local_imm(v,m!=0);
        else {
          static const int cc[]={-1,AIR_CC_SLT,AIR_CC_EQ,AIR_CC_SLE,
                                  AIR_CC_SGT,AIR_CC_NE,AIR_CC_SGE};
          int pred=cc[m];
          if (pred>AIR_CC_NE && (fa==2 || fb==2)) pred+=4;
          v->op=AIR_ICMP; v->aux=pred; v->a=a->a; v->b=a->b;
          air_local_new_use(uses,v->a); air_local_new_use(uses,v->b);
        }
        return i;
      }
    }
    /* Two comparisons against zero can share one OR. Materialize it
     * only where both original comparisons are unused elsewhere. */
    int cc=op==AIR_AND?AIR_CC_EQ:op==AIR_OR?AIR_CC_NE:-1;
    if (a->op==AIR_ICMP && a->aux==cc && b->op==AIR_ICMP && b->aux==cc &&
        f->v[a->b].op==AIR_IMM && !f->v[a->b].imm &&
        f->v[b->b].op==AIR_IMM && !f->v[b->b].imm &&
        air_int_width(f->v[a->a].type)==64 && air_int_width(f->v[b->a].type)==64 &&
        air_local_only_user(uses,f,blk,v->a,i) &&
        air_local_only_user(uses,f,blk,v->b,i)) {
      unsigned slot=v->a>v->b?v->a:v->b, zero=a->b;
      unsigned lhs=a->a, rhs=b->a;
      f->v[slot]=(AirValue){.op=AIR_OR,.type=AIR_U64,.a=lhs,.b=rhs,
                            .line=f->v[slot].line};
      v->op=AIR_ICMP; v->aux=cc; v->a=slot; v->b=zero;
      air_local_new_use(uses,lhs); air_local_new_use(uses,rhs);
      air_local_new_use(uses,zero);
      return i;
    }
    if (b->op==AIR_IMM && a->op!=AIR_IMM) {
      AirLocalBits k=air_local_bits(f,a);
      if (op==AIR_AND && a->type==v->type && (b->imm|k.zero)==UINT64_MAX)
        return v->a;
      if (op==AIR_OR && a->type==v->type && (b->imm&k.one)==b->imm)
        return v->a;
    }
  }

  unsigned width=air_int_width(v->type);
  if (!width || air_int_width(a->type)!=width || air_int_width(b->type)!=width)
    return i;

  /* Bitfield extract: ((x >> c) & m) << c -> x & (m << c). */
  if (op==AIR_SHL) {
    AirValue *anded = a->op==AIR_AND ? a : b->op==AIR_AND ? b : NULL;
    if (anded && (f->v[anded->a].op==AIR_SHR || f->v[anded->b].op==AIR_SHR)) {
      unsigned r=air_local_bitfield_extract(f,blk,uses,i);
      if (r!=UINT32_MAX) return r;
    }
  }

  if (op==AIR_ADD || op==AIR_SUB) {
    if (a->op==AIR_MUL && b->op==AIR_MUL && air_local_factor_products(f,blk,uses,i,0,0))
      return i;
    unsigned other=UINT32_MAX;
    if (op==AIR_SUB && a->op==AIR_ADD)
      other=air_local_other(a,v->b,1);
    else if (op==AIR_ADD && a->op==AIR_SUB && a->b==v->b) other=a->a;
    else if (op==AIR_ADD && b->op==AIR_SUB && b->b==v->a) other=b->a;
    if (other!=UINT32_MAX && f->v[other].type==v->type) return other;
  }

  if (b->op!=AIR_IMM || a->op==AIR_IMM) return i;
  int additive=(op==AIR_ADD || op==AIR_SUB) &&
               (a->op==AIR_ADD || a->op==AIR_SUB);
  int shifts=op==AIR_SHL || op==AIR_SHR || op==AIR_SAR;
  if (!additive && a->op!=op) return i;
  if (a->op!=AIR_ADD && a->op!=AIR_SUB && a->op!=AIR_AND && a->op!=AIR_OR &&
      a->op!=AIR_XOR && a->op!=AIR_SHL && a->op!=AIR_SHR && a->op!=AIR_SAR)
    return i;
  if (f->v[a->b].op!=AIR_IMM || air_int_width(f->v[a->a].type)!=width)
    return i;
  uint64_t c1=f->v[a->b].imm, c2=b->imm, c;
  if (shifts) {
    unsigned total=0;
    int proved = op==AIR_SHL ? air_local_combine_shl(width,(unsigned)c1,(unsigned)c2,&total)
               : op==AIR_SHR ? air_local_combine_shr(width,(unsigned)c1,(unsigned)c2,&total)
               : air_local_combine_sar(width,(unsigned)c1,(unsigned)c2,&total);
    if (proved) c=total;
    else {
      /* Do not use the legacy 64-bit masked-count fold on narrow values. */
      if (width!=64) return i;
      c=(c1&63u)+(c2&63u);
      if (c>=64 && op!=AIR_SAR) {
        air_local_imm(v,0);
        return i;
      }
      if (c>=64) c=63;
    }
  } else if (additive) {
    c=(a->op==AIR_SUB?UINT64_C(0)-c1:c1)+(op==AIR_SUB?UINT64_C(0)-c2:c2);
    op=AIR_ADD;
  } else {
    c=air_fold_bin(op,c1,c2);
  }
  if (width<64) c&=(UINT64_C(1)<<width)-1;
  unsigned lhs=a->a;
  if (f->v[lhs].type==v->type && air_is_identity_rhs(op,v->type,c)) return lhs;
  unsigned slot=v->a;
  if (!air_local_only_user(uses,f,blk,slot,i)) return i;
  air_local_imm(a,c);
  v->op=op; v->a=lhs; v->b=slot; v->flags=0;
  air_local_new_use(uses,lhs);
  return i;
}
