static bool cpointer(Type *t) {
  return t->kind == TY_PTR || t->kind == TY_ARRAY || t->kind == TY_FN
      || t->kind == TY_NULLPTR;
}
static bool crecord(Type *t) {
  return t->kind == TY_STRUCT || t->kind == TY_UNION || t->kind == TY_COMPLEX
      || t->kind == TY_VECTOR;
}
static CV cexpr(CL *,const Expr *);
static void cinit(CL *,Type *,CV,const Expr *);
static void cstmt(CL *,const Stmt *);
static CV cscale(CL *c,CV n,Type *it,Type *elem,SrcLoc at) {
  if (!elem||elem->kind==TY_VOID||elem->kind==TY_FN)return ccast(c,it,n,c->i64,at);
  if (elem->incomplete)fe_error(at,"incomplete element stride in C IR");
  CV wide = ccast(c,it,n,c->i64,at), sz = cextent(c,elem,c->i64,at);
  return cbinary(c,X_MUL,c->i64,wide,sz,at);
}
static unsigned caccess_alignment(const Expr *e) {
  unsigned a = e->type->align;
  if (e->kind==X_FIELD) {
    unsigned fa = fe_field_alignment(e->field), owner = caccess_alignment(e->a);
    if (fa&&fa<a)a = fa;
    if (owner<a)a = owner;
  }
  else if (e->kind==X_INDEX) {
    const Expr *base = e->a;
    if (base->kind==X_CAST&&base->a&&base->a->type->kind==TY_ARRAY)base =
        base->a;
    if (base->type->kind==TY_ARRAY) {
      unsigned ba = caccess_alignment(base);
      if (ba<a)a = ba;
    }
  }
  return a;
}
static void csan_alignment(CL *c,const Expr *e,CV address) {
  if (!(c->m->sanitizer&AIR_SAN_UNDEFINED)||e->type->address_space||e->type->kind==TY_FN)return;
  SrcLoc l = e->loc;
  if (e->kind==X_DEREF)cir_ubsan_check(c->m,c->f,c->block,AIR_UB_NULL,64,AIR_UB_UNSIGNED,address,0,l);
  unsigned a = caccess_alignment(e);
  if (a>1)cir_ubsan_check(c->m,c->f,c->block,AIR_UB_ALIGN,64,AIR_UB_UNSIGNED,address,cint(c,c->u64,a,l),l);
}
static CV caddr(CL *c,const Expr *e);
static CV caddr_impl(CL *c,const Expr *e,bool access) {
  switch (e->kind) {
    case X_VAR : return chome(c,e->var);
    case X_STRING : return cstring(c,e);
    case X_DEREF : {
      CV p = cexpr(c,e->a);
      if (access)csan_alignment(c,e,p);
      return p;
    }
    case X_INDEX : {
      CV a = cexpr(c,e->a), b = cexpr(c,e->b);
      if (access&&(c->m->sanitizer&AIR_SAN_UNDEFINED)) {
        const Expr *arr = e->a;
        if (arr->kind==X_CAST&&arr->a&&arr->a->type->kind==TY_ARRAY)arr =
            arr->a;
        /* The GNU default treats trailing member arrays as flexible. The
         strict level 3 option checks exactly their declared bound. */
        bool trailing = arr->kind == X_FIELD && arr->a->type->kind == TY_STRUCT
            && !arr->field->next;
        if (arr->type->kind==TY_ARRAY&&!arr->type->incomplete&&!p_is_vm(arr->type)&&arr->type->count&&e->b->type->bits<=64&&
         (!trailing||c->m->sanitizer_strict_flex)) {
          unsigned flags = e->b->type->uns ? AIR_UB_UNSIGNED : 0;
          cir_ubsan_check(c->m,c->f,c->block,AIR_UB_BOUNDS,e->b->type->bits,flags,b,cint(c,c->u64,arr->type->count,e->loc),e->loc);
        }
      }
      CV p = cptroff(c,a,cscale(c,b,e->b->type,e->type,e->loc),e->loc);
      if (access)csan_alignment(c,e,p);
      return p;
    }

    case X_FIELD : {
      const Expr *owner = e->a;
      /* Selecting a member uses the containing lvalue's address, not a
       value read of the whole aggregate. The member carries its inherited
       volatile qualification and is accessed separately, if required. */
      CV base = cvolatile_record(owner->type) && p_expr_is_lvalue(owner) ?
      caddr(c,owner) : cexpr(c,owner);
      CV p = cptroff(c,base,cint(c,c->i64,e->field->offset,e->loc),e->loc);
      if (access&&!e->field->pending.bit&&!e->field->bit_width)csan_alignment(c,e,p);
      return p;
    }
    case X_INIT_LIST : {
      if (e->of_type)ccapture(c,e->of_type);
      CV p = ctmp(c,e->type,e->loc);
      cinit(c,e->type,p,e);
      return p;
    }
    default : fe_error(e->loc,"C IR: expression kind %d has no address",e->kind);
  }
}
static CV caddr(CL *c,const Expr *e) {
  return caddr_impl(c,e,false);
}
static CV caccess_addr(CL *c,const Expr *e) {
  return caddr_impl(c,e,true);
}
/* Bit-field lowering works on a 64-bit carrier, or on a 128-bit carrier
   when a field exceeds or crosses one word. */
static CV ccarrier_bits(CL *c,Type *t,uint64_t lo,uint64_t hi,SrcLoc at) {
  if (t->bits<=64)return cint(c,t,lo,at);
  return ci(c,(CirInst){.op=CIR_CONST,.type=cir_type(t),.imm=lo,.hi=hi,.loc=at});
}
static void cwidth_mask(unsigned n,uint64_t *lo,uint64_t *hi) {
  if (n>=128) {
    *lo = *hi = ~UINT64_C(0);
  }
  else if (n>=64) {
    *lo = ~UINT64_C(0);
    *hi = n == 64 ? 0 : (UINT64_C(1) << (n-64))-1;
  }
  else {
    *lo = (UINT64_C(1) << n)-1;
    *hi = 0;
  }
}
static void cbits_shift_left(uint64_t *lo,uint64_t *hi,unsigned n) {
  if (!n)return;
  if (n>=128) {
    *lo = *hi = 0;
  }
  else if (n>=64) {
    *hi = *lo << (n-64);
    *lo = 0;
  }
  else {
    *hi = (*hi << n) | (*lo >> (64-n));
    *lo <<= n;
  }
}
/* Aggressive ISO C23 6.5p7 TBAA: classify ordinary non-cast, non-union scalar
   and pointer lvalues (declared objects, non-union struct fields, arrays, and
   non-cast typed pointer derefs). Character types (rank 1), _Bool, enums,
   unions, explicit pointer casts (e.g. *(int*)voidp), bit-fields, volatile,
   atomic, and may_alias TUs stay untagged (0). */
static bool ctbaa_is_clean_lvalue(const Expr *e) {
  for (unsigned depth = 0; e && depth < 16; depth++) {
    if (e->kind == X_VAR) {
      const Var *v = e->var;
      return v && v->kind == V_OBJECT &&
      !fe_var_link_alias(v) && !fe_var_asm_name(v) && !fe_var_register_name(v);
    }
    if (e->kind == X_FIELD) {
      if (!e->a || !e->a->type) return false;
      Type *agg = e->a->type;
      if (agg->kind == TY_PTR && agg->base) agg = agg->base;
      if (agg->kind != TY_STRUCT) return false; /* TY_UNION stays untagged */
      e = e->a;
      continue;
    }
    if (e->kind == X_INDEX) {
      const Expr *base = e->a;
      if (base && base->kind == X_CAST && base->a && base->a->type &&
          base->a->type->kind == TY_ARRAY && base->type->kind == TY_PTR &&
          fe_types_compatible(base->type->base, base->a->type->base, true))
      base = base->a;
      if (!base || base->kind == X_CAST || base->kind == X_ADDR) return false;
      if (base->kind == X_VAR || base->kind == X_FIELD ||
          base->kind == X_DEREF || base->kind == X_INDEX) {
        e = base;
        continue;
      }
      return true;
    }
    if (e->kind == X_DEREF) {
      const Expr *ptr = e->a;
      if (!ptr || ptr->kind == X_CAST || ptr->kind == X_ADDR) return false;
      if (ptr->kind == X_FIELD) {
        e = ptr;
        continue;
      }
      return true;
    }
    return false;
  }
  return false;
}
static unsigned ctbaa_access(CL *c,const Expr *e) {
  if (!c->m->scalar_tbaa||!e||!e->type)return 0;
  Type *t = e->type;
  if (t->is_volatile||t->is_atomic||t->address_space||t->incomplete)return 0;
  if (!ctbaa_is_clean_lvalue(e))return 0;
  unsigned cls = 0;
  if (t->kind==TY_INT&&t->rank>=2&&t->rank<=5&&t->bits==8*t->size)
  cls = t->size == 2 ? AIR_AA_C_INT16 : t->size == 4
      ? AIR_AA_C_INT32 : t->size == 8 ? AIR_AA_C_INT64 : 0;
  else if (t->kind==TY_FLOAT&&!t->float_family&&t->bits==8*t->size)
  cls = t->size == 4 ? AIR_AA_C_FLOAT32 : t->size == 8 ? AIR_AA_C_FLOAT64 : 0;
  else if (t->kind==TY_PTR)
  cls = AIR_AA_C_PTR;
  return cls ? (AIR_AA_C_SCALAR_TAG | AIR_AA_C_DECLARED | cls) : 0;
}
/* A bit-field load and the value of its assignment use the same signed
   extension of an already-truncated carrier. */
static CV cfield_value(CL *c,Type *carrier,CV bits,const Expr *field) {
  unsigned w = field->field->bit_width;
  if (w<carrier->bits&&!field->type->uns) {
    uint64_t lo, hi;
    cwidth_mask(1,&lo,&hi);
    cbits_shift_left(&lo,&hi,w-1);
    CV sign = ccarrier_bits(c,carrier,lo,hi,field->loc);
    bits = cbinary(c,X_SUB,carrier,cbinary(c,X_XOR,carrier,bits,sign,field->loc),sign,field->loc);
  }
  return ccast(c,carrier,bits,field->type,field->loc);
}
/* Preserve surrounding bits with precisely one original-width read only
   when a partial byte is written. 'byte' carries the field's volatility. */
static void cfield_store_byte(CL *c,Type *byte,CV p,CV v,uint8_t mask,SrcLoc at) {
  if (mask!=255) {
    CV cur = cload(c,byte,p,at);
    CV keep = cint(c,byte,(uint8_t)~mask,at);
    v = cbinary(c,X_OR,byte,v,cbinary(c,X_AND,byte,cur,keep,at),at);
  }
  cstore(c,byte,p,v,at);
}
static bool cfield_plain_storage(const Expr *);
/* Only the byte(s) intersecting this field contribute to its value. Use
   one unaligned scalar read for a one- or two-byte span. Do not widen a
   read to a convenient power of two, touch a neighboring byte, or replace
   the byte definitions of a local object that can be scalarized. */
static bool cfield_span_read(CL *c,const Expr *e,CV base,CV *out) {
  if (!c->m->bitfield_span_loads||!c->f||c->f->ms_abi||!e->a||!e->field||
     !e->type||e->type->kind!=TY_INT||!e->type->uns||
     e->type->bits>64||e->type->bits!=e->type->size*8u)return false;
  const Expr *owner = e->a;
  if (owner->kind!=X_DEREF||!owner->a||owner->a->kind!=X_VAR||
     !owner->type||owner->type->kind!=TY_STRUCT||!cfield_plain_storage(e))return false;
  const Field *f = e->field;
  const Type *t = owner->type;
  if (!f->type||f->type->is_volatile||f->type->is_atomic||f->type->address_space||
     f->pending.pack||f->pending.packed||(fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))return false;
  unsigned width = f->bit_width, off = f->bit_offset;
  if (!width||width>16||off+width>64)return false;
  unsigned first = off / 8u, shift = off&7u, n = (shift+width+7u) / 8u;
  if ((n!=1&&n!=2)||(!first&&n==1)||f->offset>t->size||first+n>t->size-f->offset)return false;
  Type *word = n == 1 ? c->u8 : fe_integer(16,true,2);
  Type access = *word;
  access.align = 1;
  SrcLoc loc = e->loc;
  CV addr = first ? cptroff(c,base,cint(c,c->i64,first,loc),loc) : base;
  CV v = cload(c,&access,addr,loc);
  if (shift)v = cbinary(c,X_SHR,word,v,cint(c,word,shift,loc),loc);
  if (width<n*8u)v = cbinary(c,X_AND,word,v,cint(c,word,(UINT64_C(1)<<width)-1,loc),loc);
  *out = ccast(c,word,v,e->type,loc);
  return true;
}
static CV cfield_read(CL *c,const Expr *e,CV p) {
  if (e->kind!=X_FIELD||!e->field->bit_width) {
    unsigned tag = ctbaa_access(c,e);
    if (!tag)return cload(c,e->type,p,e->loc);
    CirType t = cir_type(e->type);
    return ci(c,(CirInst){.op=CIR_LOAD,.type=t,.a=p,.imm=tag,.loc=e->loc});
  }
  CV direct;
  if (cfield_span_read(c,e,p,&direct))return direct;
  unsigned width = e->field->bit_width, off = e->field->bit_offset;
  bool wide = width > 64 || off+width > 64;
  Type *u = wide ? fe_integer(128,true,6) : c->u64;
  Type byte = *c->u8;
  if (e->type->is_volatile)byte.is_volatile = true;
  CV v = ccarrier_bits(c,u,0,0,e->loc);
  unsigned bytes = (off+width+7) / 8;
  for (unsigned i=0;i<bytes&&i<16;i++) {
    CV q = cptroff(c,p,cint(c,c->i64,i,e->loc),e->loc);
    CV b = ccast(c,&byte,cload(c,&byte,q,e->loc),u,e->loc);
    if (i)b = cbinary(c,X_SHL,u,b,ccarrier_bits(c,u,i*8,0,e->loc),e->loc);
    v = cbinary(c,X_OR,u,v,b,e->loc);
  }
  if (off)v = cbinary(c,X_SHR,u,v,ccarrier_bits(c,u,off,0,e->loc),e->loc);
  if (bytes>16) {
    /* A packed field can start inside a byte and continue past the 128-bit
       carrier. Since width<=128 and off<8, only the next byte contributes. */
    CV q = cptroff(c,p,cint(c,c->i64,16,e->loc),e->loc);
    CV hi = ccast(c,&byte,cload(c,&byte,q,e->loc),u,e->loc);
    v = cbinary(c,X_OR,u,v,
      cbinary(c,X_SHL,u,hi,ccarrier_bits(c,u,128-off,0,e->loc),e->loc),e->loc);
  }
  if (width<u->bits) {
    uint64_t lo, hi;
    cwidth_mask(width,&lo,&hi);
    v = cbinary(c,X_AND,u,v,ccarrier_bits(c,u,lo,hi,e->loc),e->loc);
  }
  return cfield_value(c,u,v,e);
}
/* Only ordinary C storage participates. Follow the actual containing
   lvalue, including pointer pointees, rather than relying on the scalar
   member's qualifiers alone. Unknown lvalue forms remain conservative. */
static bool cfield_plain_storage(const Expr *e) {
  for (unsigned depth=0;e&&depth<32;depth++) {
    if (!e->type||e->type->is_volatile||e->type->is_atomic||e->type->address_space)
    return false;
    switch (e->kind) {
      case X_VAR : case X_INIT_LIST : return true;
      case X_FIELD : e = e->a;
      continue;
      case X_DEREF : case X_INDEX : {
        const Expr *ptr = e->a;
        Type *p = ptr ? ptr->type : NULL;
        if (!p||!p->base||p->base->is_volatile||p->base->is_atomic||
         p->address_space||p->base->address_space)return false;
        /* Array decay can lose the containing aggregate's qualifiers.
         Follow the original array lvalue and explicit address-of rather
         than relying on the resulting pointer type alone. */
        if (ptr->kind==X_CAST) {
          if (!ptr->a||!ptr->a->type||ptr->a->type->kind!=TY_ARRAY)return false;
          e = ptr->a;
          continue;
        }
        if (ptr->kind==X_ADDR) {
          e = ptr->a;
          continue;
        }
        /* These are pointer values read or returned directly. Pointer
         arithmetic, conditional and comma expressions can hide a decay
         from qualified array storage; leave those unknown paths alone. */
        return ptr->kind == X_VAR || ptr->kind == X_FIELD ||
        ptr->kind == X_INDEX || ptr->kind == X_DEREF || ptr->kind == X_CALL;
      }
      default : return false;
    }
  }
  return false;
}
static CV cwrite(CL *c,const Expr *lhs,CV p,CV v) {
  if (lhs->type->kind==TY_VECTOR&&lhs->type->is_volatile)
  fe_error(lhs->loc,"native volatile V4SF accesses are not implemented");
  if (lhs->kind==X_FIELD&&lhs->field->bit_width) {
    unsigned w = lhs->field->bit_width, off = lhs->field->bit_offset;
    bool wide = w > 64 || off+w > 64;
    Type *u = wide ? fe_integer(128,true,6) : c->u64;
    uint64_t mlo, mhi;
    cwidth_mask(w,&mlo,&mhi);
    cbits_shift_left(&mlo,&mhi,off);
    Type byte = *c->u8;
    SrcLoc l = lhs->loc;
    CV raw = ccast(c,lhs->type,v,u,l);
    if (lhs->type->is_volatile)byte.is_volatile = true;
    CV bits = off ? cbinary(c,X_SHL,u,raw,ccarrier_bits(c,u,off,0,l),l) : raw;
    CV truncated = cbinary(c,X_AND,u,bits,ccarrier_bits(c,u,mlo,mhi,l),l);
    unsigned bytes = (off+w+7) / 8;
    for (unsigned i=0;i<bytes&&i<16;i++) {
      uint8_t m = (uint8_t)(i < 8 ? mlo >> (i*8) : mhi >> ((i-8)*8));
      /* Unpacked fields can start several bytes into their allocation
         unit. Earlier bytes have no field bits: even an unchanged RMW
         accesses bytes outside this field. The lvalue and RHS are already
         evaluated. Keep volatile/atomic/segmented access behavior intact. */
      if (!m&&(c->omit_zero_bitfield_bytes||c->trace_zero_bitfield_bytes)) {
        bool plain = cfield_plain_storage(lhs);
        if (c->trace_zero_bitfield_bytes) {
          FILE *f = fopen(c->trace_zero_bitfield_bytes,"a");
          if (f) {
            fprintf(f,"%s %u %u %u %u %u\n",c->fn->name,l.line,w,off,i,plain);
            fclose(f);
          }
        }
        if (plain&&c->omit_zero_bitfield_bytes)continue;
      }
      CV q = cptroff(c,p,cint(c,c->i64,i,l),l);
      CV tmp = i ? cbinary(c,X_SHR,u,truncated,ccarrier_bits(c,u,8*i,0,l),l) : truncated;
      CV b = ccast(c,u,tmp,&byte,l);
      cfield_store_byte(c,&byte,q,b,m,l);
    }
    if (bytes>16) {
      /* Bits 128.. of (value << off) belong to the byte after the carrier. */
      uint64_t elo, ehi;
      cwidth_mask(off+w-128,&elo,&ehi);
      unsigned char em = (unsigned char)elo;
      CV q = cptroff(c,p,cint(c,c->i64,16,l),l);
      CV src = ccast(c,u,cbinary(c,X_SHR,u,raw,ccarrier_bits(c,u,128-off,0,l),l),&byte,l);
      CV b = cbinary(c,X_AND,&byte,src,cint(c,&byte,em,l),l);
      cfield_store_byte(c,&byte,q,b,em,l);
      /* The shifted carrier alone lost the spilled high bits. Return the
         original scalar reduced to field width, not the two storage pieces
         recombined before unshifting. Never reread a volatile field. */
      cwidth_mask(w,&mlo,&mhi);
      truncated = w == u->bits ? raw : cbinary(c,X_AND,u,raw,ccarrier_bits(c,u,mlo,mhi,l),l);
    } else if (off)truncated = cbinary(c,X_SHR,u,truncated,ccarrier_bits(c,u,off,0,l),l);
    return cfield_value(c,u,truncated,lhs);
  }
  unsigned tag = ctbaa_access(c,lhs);
  if (tag)ci(c,(CirInst){.op=CIR_STORE,.type=cir_type(lhs->type),.a=p,.b=v,
                       .imm=tag,.loc=lhs->loc});
  else cstore(c,lhs->type,p,v,lhs->loc);
  return v;
}
