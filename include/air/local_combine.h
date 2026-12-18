/* Included by block_ir.h. Bounded integer identities inspired by
 * GCC's match.pd. No CFG queries, extra allocation, or fixpoint sweep. */
#pragma once

typedef struct {
  int *user;
  unsigned start, end;
  int ready;
} AirLocalUses;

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

static unsigned air_local_other(const AirValue *v, unsigned id, int commutes) {
  if (v->b==id) return v->a;
  if (commutes && v->a==id) return v->b;
  return UINT32_MAX;
}

static void air_local_imm(AirValue *v, uint64_t bits) {
  v->op=AIR_IMM;
  v->imm=bits;
}

typedef struct { uint64_t zero, one; } AirLocalBits;

static AirLocalBits air_local_bits_depth(const AirFunction *f, const AirValue *v,
                                         int depth) {
  AirLocalBits k={0,0};
  if (air_is_float_type(v->type)) return k;
  if (v->op==AIR_IMM) return (AirLocalBits){~v->imm,v->imm};
  if (air_is_boolean(v)) return (AirLocalBits){~UINT64_C(1),0};
  if (v->op==AIR_ZEXT ||
      (v->op==AIR_LOAD && !(v->aux&~15))) {
    unsigned width=(unsigned)v->aux;
    if (width==1 || width==2 || width==4)
      k.zero=UINT64_MAX<<(width*8);
    return k;
  }
  if (depth<=0 || air_int_width(v->type)!=64) return k;
  if (v->op==AIR_AND || v->op==AIR_OR || v->op==AIR_XOR) {
    AirLocalBits ka=air_local_bits_depth(f,&f->v[v->a],depth-1);
    AirLocalBits kb=air_local_bits_depth(f,&f->v[v->b],depth-1);
    if (v->op==AIR_AND) {
      k.zero=ka.zero|kb.zero;
      k.one=ka.one&kb.one;
    } else if (v->op==AIR_OR) {
      k.zero=ka.zero&kb.zero;
      k.one=ka.one|kb.one;
    } else {
      k.zero=(ka.zero&kb.zero)|(ka.one&kb.one);
      k.one=(ka.zero&kb.one)|(ka.one&kb.zero);
    }
  } else if ((v->op==AIR_SHR || v->op==AIR_SHL) && f->v[v->b].op==AIR_IMM) {
    unsigned sh=(unsigned)(f->v[v->b].imm&63u);
    AirLocalBits ka=air_local_bits_depth(f,&f->v[v->a],depth-1);
    if (v->op==AIR_SHR) {
      uint64_t top=sh?(UINT64_MAX<<(64-sh)):0;
      k.zero=top|(ka.zero>>sh);
      k.one=ka.one>>sh;
    } else {
      uint64_t low=sh?((UINT64_C(1)<<sh)-1):0;
      k.zero=low|(ka.zero<<sh);
      k.one=ka.one<<sh;
    }
  } else if (v->op==AIR_SELECT) {
    AirLocalBits kb=air_local_bits_depth(f,&f->v[v->b],depth-1);
    AirLocalBits kc=air_local_bits_depth(f,&f->v[v->c],depth-1);
    k.zero=kb.zero&kc.zero;
    k.one=kb.one&kc.one;
  }
  return k;
}

static AirLocalBits air_local_bits(const AirFunction *f, const AirValue *v) {
  return air_local_bits_depth(f,v,4);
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
  if (air_is_boolean(v) && air_int_width(v->type)==64) return ext->a;
  if (air_int_width(v->type)==64) {
    AirLocalBits bits=air_local_bits(f,v);
    uint64_t need=ext->op==AIR_ZEXT?(UINT64_MAX<<(width*8))
                                   :(UINT64_MAX<<(width*8-1));
    if ((bits.zero&need)==need) return ext->a;
    if (ext->op==AIR_SEXT && v->op==AIR_SAR && f->v[v->b].op==AIR_IMM &&
        (f->v[v->b].imm&63u)>=64u-width*8u)
      return ext->a;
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
  if (v->aux>AIR_CC_NE || a->op!=b->op ||
      (a->op!=AIR_ADD && a->op!=AIR_SUB && a->op!=AIR_XOR)) return 0;
  unsigned width=air_int_width(a->type);
  if (!width || air_int_width(b->type)!=width) return 0;
  int commutes=a->op!=AIR_SUB;
  unsigned x,y;
  if (a->a==b->a) { x=a->b; y=b->b; }
  else if (a->b==b->b) { x=a->a; y=b->a; }
  else if (commutes && a->a==b->b) { x=a->b; y=b->a; }
  else if (commutes && a->b==b->a) { x=a->a; y=b->b; }
  else return 0;
  if (air_int_width(f->v[x].type)!=width || air_int_width(f->v[y].type)!=width)
    return 0;
  *out_x=x; *out_y=y;
  return 1;
}

/* lt, eq, gt masks; equality is shared, ordering needs one signedness. */
static int air_local_cc_family(int cc) {
  return cc<=AIR_CC_NE?0:cc<=AIR_CC_SGE?1:2;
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
  static const uint64_t shape[AIR_OP_COUNT]={
    [AIR_ADD]=OPBIT(ADD)|OPBIT(SUB),
    [AIR_SUB]=OPBIT(ADD)|OPBIT(SUB),
    [AIR_AND]=BITS, [AIR_OR]=BITS, [AIR_XOR]=OPBIT(XOR)|OPBIT(ICMP),
    [AIR_ICMP]=BITS|OPBIT(SUB)|OPBIT(ADD)|OPBIT(XOR),
    [AIR_SHL]=OPBIT(SHL), [AIR_SHR]=OPBIT(SHR), [AIR_SAR]=OPBIT(SAR)
  };
  _Static_assert(AIR_SAR<64 && AIR_LOAD<64 && AIR_SELECT<64,
                 "extend local combine producer opcode mask");
#undef BITS
#undef OPBIT
  unsigned a=(unsigned)lhs, b=(unsigned)rhs;
  return ((a<64 ? shape[op]>>a : 0)|(b<64 ? shape[op]>>b : 0))&1u;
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
  AirCc cc = outer.family == 1
              ? (outer.max ? AIR_CC_SLE : AIR_CC_SGE)
              : (outer.max ? AIR_CC_ULE : AIR_CC_UGE);
  int nonrestrictive = air_fold_icmp(cc, f->v[outer.literal].imm,
                                    f->v[inner.literal].imm);
  if (outer.max == inner.max) return nonrestrictive ? outer.input : i;
  /* With opposite directions, equal or crossed bounds force a constant. */
  AirCc opposite = outer.family == 1
                    ? (outer.max ? AIR_CC_SGE : AIR_CC_SLE)
                    : (outer.max ? AIR_CC_UGE : AIR_CC_ULE);
  return air_fold_icmp(opposite, f->v[outer.literal].imm,
                      f->v[inner.literal].imm) ? outer.literal : i;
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
      x != y || alower == blower || air_local_cc_family(a->aux) != air_local_cc_family(b->aux))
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

static inline unsigned air_local_combine(AirFunction *f, const AirBlock *blk,
                                         AirLocalUses *uses, unsigned i) {
  AirValue *v=&f->v[i];
  AirOp op=v->op;
  if (op==AIR_SELECT) {
    const AirValue *c=&f->v[v->a], *yes=&f->v[v->b], *no=&f->v[v->c];
    if (air_is_float_type(v->type)) return i;
    if (yes->type!=v->type || no->type!=v->type) return i;
    if (v->b==v->c) return v->b;
    if (c->op==AIR_IMM && !air_is_float_type(c->type))
      return c->imm?v->b:v->c;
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
    return air_local_fold_bounds(f, i);
  }

  if (op!=AIR_ADD && op!=AIR_SUB && op!=AIR_AND && op!=AIR_OR && op!=AIR_XOR &&
      op!=AIR_ICMP && op!=AIR_SHL && op!=AIR_SHR && op!=AIR_SAR) return i;
  AirValue *a=&f->v[v->a], *b=&f->v[v->b];
  if (air_is_float_type(v->type) || air_is_float_type(a->type) ||
      air_is_float_type(b->type)) return i;

  if ((op==AIR_ADD || op==AIR_AND || op==AIR_OR || op==AIR_XOR) &&
      a->op==AIR_IMM && (b->op==op || (op==AIR_ADD && b->op==AIR_SUB))) {
    unsigned t=v->a; v->a=v->b; v->b=t; a=&f->v[v->a]; b=&f->v[v->b];
  }
  if (op==AIR_ICMP) {
    if (a->op==AIR_IMM && b->op!=AIR_IMM && v->aux<=AIR_CC_NE) {
      unsigned t=v->a; v->a=v->b; v->b=t; a=&f->v[v->a]; b=&f->v[v->b];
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
    if (v->aux<=AIR_CC_NE && c==0 && (a->op==AIR_SUB || a->op==AIR_XOR) &&
        air_int_width(a->type)==64 && air_int_width(f->v[a->a].type)==64 &&
        air_int_width(f->v[a->b].type)==64) {
      v->a=a->a; v->b=a->b;
      air_local_new_use(uses,v->a); air_local_new_use(uses,v->b);
      return i;
    }
    AirLocalBits k=air_local_bits(f,a);
    int eq=v->aux==AIR_CC_EQ, ne=v->aux==AIR_CC_NE;
    if ((eq || ne) && ((c&k.zero) || (~c&k.one))) {
      air_local_imm(v,ne);
      return i;
    }
    if (k.zero || k.one) {
      uint64_t lo=k.one, hi=~k.zero;
      switch (v->aux) {
      case AIR_CC_ULT:
        if (hi<c || lo>=c) air_local_imm(v,hi<c);
        break;
      case AIR_CC_ULE:
        if (hi<=c || lo>c) air_local_imm(v,hi<=c);
        break;
      case AIR_CC_UGT:
        if (lo>c || hi<=c) air_local_imm(v,lo>c);
        break;
      case AIR_CC_UGE:
        if (lo>=c || hi<c) air_local_imm(v,lo>=c);
        break;
      }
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
    if (op==AIR_AND && a->op==AIR_ICMP && b->op==AIR_ICMP &&
        air_local_fold_interval(f,blk,uses,i)) return i;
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
  if (op==AIR_ADD || op==AIR_SUB) {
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
  if (f->v[a->b].op!=AIR_IMM || air_int_width(f->v[a->a].type)!=width ||
      (shifts && width!=64))
    return i;
  uint64_t c1=f->v[a->b].imm, c2=b->imm, c;
  if (shifts) {
    c=(c1&63u)+(c2&63u);
    if (c>=64 && op!=AIR_SAR) {
      air_local_imm(v,0);
      return i;
    }
    if (c>=64) c=63;
  } else if (additive) {
    c=(a->op==AIR_SUB?UINT64_C(0)-c1:c1)+(op==AIR_SUB?UINT64_C(0)-c2:c2);
    op=AIR_ADD;
  } else {
    c=air_fold_bin(op,c1,c2);
  }
  if (width<64) c&=(UINT64_C(1)<<width)-1;
  unsigned lhs=a->a;
  if (f->v[lhs].type==v->type && air_is_identity_rhs(op,c)) return lhs;
  unsigned slot=v->a;
  if (!air_local_only_user(uses,f,blk,slot,i)) return i;
  air_local_imm(a,c);
  v->op=op; v->a=lhs; v->b=slot;
  air_local_new_use(uses,lhs);
  return i;
}
