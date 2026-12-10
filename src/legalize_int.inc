/* Legalize narrow integer SSA values to canonical low bits in GPRs. The
 * target allocators continue to choose their own physical registers. */
static int narrow_int(AirType type) {
  unsigned n = air_int_width(type);
  return n && n < 64;
}

/* Only grow IR for profitable literal arithmetic or actual narrow types.
 * Test the literal at its source width, before converting to word SSA. */
static unsigned literal_shift(const AirFunction *f, const AirValue *v,
                              unsigned *operand) {
  switch (v->op) {
  case AIR_MUL: case AIR_UDIV: case AIR_UMOD: case AIR_SDIV: case AIR_SMOD:
    break;
  default: return 0;
  }
  if (!air_int_width(v->type)) return 0;
  const AirValue *rhs=&f->v[v->b];
  *operand=v->a;
  if (v->op==AIR_MUL && rhs->op!=AIR_IMM) {
    rhs=&f->v[v->a];
    *operand=v->b;
  }
  if (rhs->op!=AIR_IMM) return 0;
  unsigned width=air_int_width(rhs->type), shift;
  if (!width) return 0;
  uint64_t bits=rhs->imm;
  if (width<64) bits&=(UINT64_C(1)<<width)-1;
  if ((v->op==AIR_SDIV || v->op==AIR_SMOD) && (bits>>(width-1))) return 0;
  return air_is_pow2(bits,&shift) ? shift : 0;
}

static int needs_integer_legalization(const AirFunction *f) {
  for (unsigned i=0;i<f->nv;i++) {
    unsigned operand;
    if (narrow_int(f->v[i].type) || literal_shift(f,&f->v[i],&operand))
      return 1;
  }
  for (unsigned i=0;i<f->nvars;i++) if (narrow_int(f->vars[i].type)) return 1;
  return 0;
}

static unsigned narrow_emit(AirFunction *w, AirValue v) {
  if (w->nv == w->vcap) {
    unsigned next = w->vcap < AIR_MAX_VALUES/2 ? 2*w->vcap : AIR_MAX_VALUES;
    if (next == w->vcap) return UINT_MAX;
    AirValue *p = realloc(w->v,next*sizeof *p);
    if (!p) return UINT_MAX;
    w->v=p;
    w->vcap=next;
  }
  w->v[w->nv]=v;
  return w->nv++;
}

static unsigned narrow_ext(AirFunction *w, unsigned id, AirType t, int sign) {
  if (id == UINT_MAX || !narrow_int(t)) return id;
  return narrow_emit(w,(AirValue){.op=sign?AIR_SEXT:AIR_ZEXT,.type=AIR_U64,
                                 .a=id,.aux=(int)(air_int_width(t)/8)});
}

static unsigned narrow_imm(AirFunction *w, uint64_t n) {
  return narrow_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=n});
}

static unsigned narrow_bin(AirFunction *w, AirOp op, unsigned a, unsigned b) {
  if (a==UINT_MAX || b==UINT_MAX) return UINT_MAX;
  return narrow_emit(w,(AirValue){.op=op,.type=AIR_U64,.a=a,.b=b});
}

static int lower_literal(AirFunction *w, AirValue *v, unsigned x,
                         AirType type, unsigned shift) {
  uint64_t mask=(UINT64_C(1)<<shift)-1;
  switch (v->op) {
  case AIR_MUL:
    v->op=AIR_SHL; v->a=x; v->b=narrow_imm(w,shift); break;
  case AIR_UDIV:
    v->op=AIR_SHR; v->a=x; v->b=narrow_imm(w,shift); break;
  case AIR_UMOD:
    v->op=AIR_AND; v->a=x; v->b=narrow_imm(w,mask); break;
  case AIR_SDIV: case AIR_SMOD: {
    x=narrow_ext(w,x,type,1);
    /* x >> k rounds down. Bias only negative inputs so it rounds to zero. */
    unsigned sign=narrow_bin(w,AIR_SAR,x,narrow_imm(w,63));
    unsigned bias=narrow_bin(w,AIR_AND,sign,narrow_imm(w,mask));
    unsigned adjusted=narrow_bin(w,AIR_ADD,x,bias);
    unsigned k=narrow_imm(w,shift);
    if (v->op==AIR_SDIV) {
      v->op=AIR_SAR; v->a=adjusted; v->b=k;
    } else {
      unsigned q=narrow_bin(w,AIR_SAR,adjusted,k);
      v->op=AIR_SUB; v->a=x; v->b=narrow_bin(w,AIR_SHL,q,k);
    }
    break;
  }
  default: return 0;
  }
  return v->a!=UINT_MAX && v->b!=UINT_MAX;
}

static unsigned abi_extend(AirFunction *w, unsigned id, AirType t, AirTarget target) {
  if (!narrow_int(t)) return id;
  /* RV64 psABI widens u32 to 32, then sign extends it to XLEN. */
  int sign=air_int_signed(t) || (target == AIR_TARGET_RV64 && air_int_width(t)==32);
  return sign ? narrow_ext(w,id,t,1) : id;
}

static void narrow_free(AirFunction *w) {
  free(w->v); free(w->block); free(w->vars); free(w->calls); free(w->call_args);
}

static int narrow_lower(AirTarget target, const AirFunction *f, AirFunction *w) {
  *w=*f;
  w->nv=0;
  w->ncalls=0;
  w->ncall_args=0;
  w->vcap=f->nv > 64 ? f->nv : 64;
  w->v=malloc(w->vcap*sizeof *w->v);
  w->block=calloc(f->nb,sizeof *w->block);
  w->bcap=f->nb;
  w->vars=calloc(f->nvars ? f->nvars : 1,sizeof *w->vars);
  w->varcap=f->nvars;
  unsigned ca=0, calls=0;
  for (unsigned i=0;i<f->nv;i++) if (f->v[i].op==AIR_CALL) {
    unsigned n=f->calls[f->v[i].aux].nargs;
    if (n>AIR_MAX_VALUES-ca) {
      w->calls=NULL; w->call_args=NULL;
      return 0;
    }
    ca+=n; calls++;
  }
  w->calls=calloc(calls?calls:1,sizeof *w->calls);
  w->call_args=calloc(ca?ca:1,sizeof *w->call_args);
  w->callcap=calls; w->call_argcap=ca;
  unsigned *map=calloc(f->nv?f->nv:1,sizeof *map);
  int ok=0;
  if (!map || !w->v || !w->block || !w->vars || !w->calls || !w->call_args) goto done;
  for (unsigned i=0;i<f->nvars;i++) {
    w->vars[i]=f->vars[i];
    if (narrow_int(w->vars[i].type)) w->vars[i].type=AIR_U64;
  }
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    AirBlock *dest=&w->block[k];
    *dest=*b;
    dest->start=w->nv;
    for (unsigned i=b->start;i<b->end;i++) {
      AirValue v=f->v[i];
      AirType type=v.type;
      int arity=air_arity(v.op);
      AirType a=arity>=1 ? f->v[v.a].type : AIR_U64;
      AirType btype=arity>=2 ? f->v[v.b].type : AIR_U64;
      if (arity>=1) v.a=map[v.a];
      if (arity>=2) v.b=map[v.b];
      if (arity==3) v.c=map[v.c];
      if (narrow_int(type)) v.type=AIR_U64;
      unsigned operand;
      unsigned shift=literal_shift(f,&f->v[i],&operand);
      if (shift) {
        if (!lower_literal(w,&v,map[operand],f->v[operand].type,shift))
          goto done;
      } else switch (v.op) {
      case AIR_IMM:
        if (narrow_int(type)) v.imm &= (UINT64_C(1)<<air_int_width(type))-1;
        break;
      case AIR_COPY:
        if (air_int_signed(a) && air_int_width(type)>air_int_width(a))
          v.a=narrow_ext(w,v.a,a,1);
        break;
      case AIR_SDIV: case AIR_SMOD:
        v.a=narrow_ext(w,v.a,a,1);
        v.b=narrow_ext(w,v.b,btype,1);
        break;
      case AIR_SAR: case AIR_I2F:
        v.a=narrow_ext(w,v.a,a,1);
        break;
      case AIR_ICMP:
        if (v.aux>=AIR_CC_SLT && v.aux<=AIR_CC_SGE) {
          v.a=narrow_ext(w,v.a,a,1);
          v.b=narrow_ext(w,v.b,btype,1);
        }
        break;
      case AIR_VSET: {
        AirType slot=f->vars[v.imm].type;
        if (narrow_int(slot)) v.a=narrow_ext(w,v.a,slot,0);
        break;
      }
      case AIR_CALL: {
        AirCall spec=f->calls[v.aux];
        unsigned start=spec.arg_start;
        spec.arg_start=w->ncall_args;
        for (unsigned j=0;j<spec.nargs;j++) {
          AirCallArg arg=f->call_args[start+j];
          arg.val=abi_extend(w,map[arg.val],f->v[arg.val].type,target);
          if (arg.val==UINT_MAX) goto done;
          w->call_args[w->ncall_args++]=arg;
        }
        if (!spec.is_short) v.a=map[v.a];
        if (spec.has_vargc_val) spec.vargc_val=map[spec.vargc_val];
        v.aux=(int)w->ncalls;
        w->calls[w->ncalls++]=spec;
        break;
      }
      default: break;
      }
      if (v.a==UINT_MAX || v.b==UINT_MAX || v.c==UINT_MAX) goto done;
      unsigned id=narrow_emit(w,v);
      if (v.op!=AIR_IMM && v.op!=AIR_VSET)
        id=narrow_ext(w,id,type,0);
      if (id==UINT_MAX) goto done;
      map[i]=id;
    }
    if (b->exit==AIR_RET || b->exit==AIR_JNZ || b->exit==AIR_JMPI) {
      dest->result=map[b->result];
      if (b->exit==AIR_RET)
        dest->result=abi_extend(w,dest->result,f->v[b->result].type,target);
      if (dest->result==UINT_MAX) goto done;
    }
    dest->end=w->nv;
  }
  ok=1;
done:
  free(map);
  return ok;
}
