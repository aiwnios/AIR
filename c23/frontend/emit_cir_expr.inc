static bool cpointer(Type *t){return t->kind==TY_PTR||t->kind==TY_ARRAY||t->kind==TY_FN||t->kind==TY_NULLPTR;}
static bool crecord(Type *t){return t->kind==TY_STRUCT||t->kind==TY_UNION||t->kind==TY_COMPLEX||t->kind==TY_VECTOR;}
static CV cexpr(CL *,const Expr *);
static void cinit(CL *,Type *,CV,const Expr *);
static void cstmt(CL *,const Stmt *);
static CV cscale(CL *c,CV n,Type *it,Type *elem,SrcLoc at){
  if(!elem||elem->kind==TY_VOID||elem->kind==TY_FN)return ccast(c,it,n,c->i64,at);
  if(elem->incomplete)fe_error(at,"incomplete element stride in C IR");
  CV wide=ccast(c,it,n,c->i64,at),sz=cextent(c,elem,c->i64,at);
  return cbinary(c,X_MUL,c->i64,wide,sz,at);
}
static unsigned caccess_alignment(const Expr *e){
  unsigned a=e->type->align;
  if(e->kind==X_FIELD){unsigned fa=fe_field_alignment(e->field),owner=caccess_alignment(e->a);if(fa&&fa<a)a=fa;if(owner<a)a=owner;}
  else if(e->kind==X_INDEX){const Expr *base=e->a;
    if(base->kind==X_CAST&&base->a&&base->a->type->kind==TY_ARRAY)base=base->a;
    if(base->type->kind==TY_ARRAY){unsigned ba=caccess_alignment(base);if(ba<a)a=ba;}}
  return a;
}
static void csan_alignment(CL *c,const Expr *e,CV address){
  if(!(c->m->sanitizer&AIR_SAN_UNDEFINED)||e->type->address_space||e->type->kind==TY_FN)return;
  SrcLoc l=e->loc;
  if(e->kind==X_DEREF)cir_ubsan_check(c->m,c->f,c->block,AIR_UB_NULL,64,AIR_UB_UNSIGNED,address,0,l);
  unsigned a=caccess_alignment(e);
  if(a>1)cir_ubsan_check(c->m,c->f,c->block,AIR_UB_ALIGN,64,AIR_UB_UNSIGNED,address,cint(c,c->u64,a,l),l);
}
static CV caddr(CL *c,const Expr *e);
static CV caddr_impl(CL *c,const Expr *e,bool access){
  switch(e->kind){
  case X_VAR:return chome(c,e->var);
  case X_STRING:return cstring(c,e);
  case X_DEREF:{CV p=cexpr(c,e->a);if(access)csan_alignment(c,e,p);return p;}
  case X_INDEX:{CV a=cexpr(c,e->a),b=cexpr(c,e->b);
    if(access&&(c->m->sanitizer&AIR_SAN_UNDEFINED)){
      const Expr *arr=e->a;if(arr->kind==X_CAST&&arr->a&&arr->a->type->kind==TY_ARRAY)arr=arr->a;
      /* The GNU default treats trailing member arrays as flexible. The
         strict level 3 option checks exactly their declared bound. */
      bool trailing=arr->kind==X_FIELD&&arr->a->type->kind==TY_STRUCT&&!arr->field->next;
      if(arr->type->kind==TY_ARRAY&&!arr->type->incomplete&&!p_is_vm(arr->type)&&arr->type->count&&e->b->type->bits<=64&&
         (!trailing||c->m->sanitizer_strict_flex)){
        unsigned flags=e->b->type->uns?AIR_UB_UNSIGNED:0;
        cir_ubsan_check(c->m,c->f,c->block,AIR_UB_BOUNDS,e->b->type->bits,flags,b,cint(c,c->u64,arr->type->count,e->loc),e->loc);
      }
    }
    CV p=cptroff(c,a,cscale(c,b,e->b->type,e->type,e->loc),e->loc);if(access)csan_alignment(c,e,p);return p;}

  case X_FIELD:{
    const Expr *owner=e->a;
    /* Selecting a member uses the containing lvalue's address, not a
       value read of the whole aggregate. The member carries its inherited
       volatile qualification and is accessed separately, if required. */
    CV base=cvolatile_record(owner->type)&&p_expr_is_lvalue(owner)?
            caddr(c,owner):cexpr(c,owner);
    CV p=cptroff(c,base,cint(c,c->i64,e->field->offset,e->loc),e->loc);
    if(access&&!e->field->pending.bit&&!e->field->bit_width)csan_alignment(c,e,p);return p;
  }
  case X_INIT_LIST:{
    if(e->of_type)ccapture(c,e->of_type);
    CV p=ctmp(c,e->type,e->loc);cinit(c,e->type,p,e);return p;
  }
  default:fe_error(e->loc,"C IR: expression kind %d has no address",e->kind);
  }
}
static CV caddr(CL *c,const Expr *e){return caddr_impl(c,e,false);}
static CV caccess_addr(CL *c,const Expr *e){return caddr_impl(c,e,true);}
/* Bit-field lowering works on a 64-bit carrier, or on a 128-bit carrier
   when a field exceeds or crosses one word. */
static CV ccarrier_bits(CL *c,Type *t,uint64_t lo,uint64_t hi,SrcLoc at){
  if(t->bits<=64)return cint(c,t,lo,at);
  return ci(c,(CirInst){.op=CIR_CONST,.type=cir_type(t),.imm=lo,.hi=hi,.loc=at});
}
static void cwidth_mask(unsigned n,uint64_t *lo,uint64_t *hi){
  if(n>=128){*lo=*hi=~UINT64_C(0);}
  else if(n>=64){*lo=~UINT64_C(0);*hi=n==64?0:(UINT64_C(1)<<(n-64))-1;}
  else {*lo=(UINT64_C(1)<<n)-1;*hi=0;}
}
static void cbits_shift_left(uint64_t *lo,uint64_t *hi,unsigned n){
  if(!n)return;
  if(n>=128){*lo=*hi=0;}
  else if(n>=64){*hi=*lo<<(n-64);*lo=0;}
  else {*hi=(*hi<<n)|(*lo>>(64-n));*lo<<=n;}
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
  if(!c->m->scalar_tbaa||!e||!e->type)return 0;
  Type *t=e->type;
  if(t->is_volatile||t->is_atomic||t->address_space||t->incomplete)return 0;
  if(!ctbaa_is_clean_lvalue(e))return 0;
  unsigned cls=0;
  if(t->kind==TY_INT&&t->rank>=2&&t->rank<=5&&t->bits==8*t->size)
    cls=t->size==2?AIR_AA_C_INT16:t->size==4?AIR_AA_C_INT32:t->size==8?AIR_AA_C_INT64:0;
  else if(t->kind==TY_FLOAT&&!t->float_family&&t->bits==8*t->size)
    cls=t->size==4?AIR_AA_C_FLOAT32:t->size==8?AIR_AA_C_FLOAT64:0;
  else if(t->kind==TY_PTR)
    cls=AIR_AA_C_PTR;
  return cls?(AIR_AA_C_SCALAR_TAG|AIR_AA_C_DECLARED|cls):0;
}
/* A bit-field load and the value of its assignment use the same signed
   extension of an already-truncated carrier. */
static CV cfield_value(CL *c,Type *carrier,CV bits,const Expr *field){
  unsigned w=field->field->bit_width;
  if(w<carrier->bits&&!field->type->uns){
    uint64_t lo,hi;cwidth_mask(1,&lo,&hi);cbits_shift_left(&lo,&hi,w-1);
    CV sign=ccarrier_bits(c,carrier,lo,hi,field->loc);
    bits=cbinary(c,X_SUB,carrier,cbinary(c,X_XOR,carrier,bits,sign,field->loc),sign,field->loc);
  }
  return ccast(c,carrier,bits,field->type,field->loc);
}
/* Preserve surrounding bits with precisely one original-width read only
   when a partial byte is written. 'byte' carries the field's volatility. */
static void cfield_store_byte(CL *c,Type *byte,CV p,CV v,uint8_t mask,SrcLoc at){
  if(mask!=255){
    CV cur=cload(c,byte,p,at);
    CV keep=cint(c,byte,(uint8_t)~mask,at);
    v=cbinary(c,X_OR,byte,v,cbinary(c,X_AND,byte,cur,keep,at),at);
  }
  cstore(c,byte,p,v,at);
}
static bool cfield_plain_storage(const Expr *);
/* Only the byte(s) intersecting this field contribute to its value. Use
   one unaligned scalar read for a one- or two-byte span. Do not widen a
   read to a convenient power of two, touch a neighboring byte, or replace
   the byte definitions of a local object that can be scalarized. */
static bool cfield_span_read(CL *c,const Expr *e,CV base,CV *out){
  if(!c->m->bitfield_span_loads||!c->f||c->f->ms_abi||!e->a||!e->field||
     !e->type||e->type->kind!=TY_INT||!e->type->uns||
     e->type->bits>64||e->type->bits!=e->type->size*8u)return false;
  const Expr *owner=e->a;
  if(owner->kind!=X_DEREF||!owner->a||owner->a->kind!=X_VAR||
     !owner->type||owner->type->kind!=TY_STRUCT||!cfield_plain_storage(e))return false;
  const Field *f=e->field;const Type *t=owner->type;
  if(!f->type||f->type->is_volatile||f->type->is_atomic||f->type->address_space||
     f->pending.pack||f->pending.packed||(fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))return false;
  unsigned width=f->bit_width,off=f->bit_offset;
  if(!width||width>16||off+width>64)return false;
  unsigned first=off/8u,shift=off&7u,n=(shift+width+7u)/8u;
  if((n!=1&&n!=2)||(!first&&n==1)||f->offset>t->size||first+n>t->size-f->offset)return false;
  Type *word=n==1?c->u8:fe_integer(16,true,2);
  Type access=*word;access.align=1;
  SrcLoc loc=e->loc;
  CV addr=first?cptroff(c,base,cint(c,c->i64,first,loc),loc):base;
  CV v=cload(c,&access,addr,loc);
  if(shift)v=cbinary(c,X_SHR,word,v,cint(c,word,shift,loc),loc);
  if(width<n*8u)v=cbinary(c,X_AND,word,v,cint(c,word,(UINT64_C(1)<<width)-1,loc),loc);
  *out=ccast(c,word,v,e->type,loc);
  return true;
}
static CV cfield_read(CL *c,const Expr *e,CV p){
  if(e->kind!=X_FIELD||!e->field->bit_width){
    unsigned tag=ctbaa_access(c,e);
    if(!tag)return cload(c,e->type,p,e->loc);
    CirType t=cir_type(e->type);
    return ci(c,(CirInst){.op=CIR_LOAD,.type=t,.a=p,.imm=tag,.loc=e->loc});
  }
  CV direct;if(cfield_span_read(c,e,p,&direct))return direct;
  unsigned width=e->field->bit_width,off=e->field->bit_offset;
  bool wide=width>64||off+width>64;
  Type *u=wide?fe_integer(128,true,6):c->u64;
  Type byte=*c->u8;
  if(e->type->is_volatile)byte.is_volatile=true;
  CV v=ccarrier_bits(c,u,0,0,e->loc);
  unsigned bytes=(off+width+7)/8;
  for(unsigned i=0;i<bytes&&i<16;i++){
    CV q=cptroff(c,p,cint(c,c->i64,i,e->loc),e->loc);
    CV b=ccast(c,&byte,cload(c,&byte,q,e->loc),u,e->loc);
    if(i)b=cbinary(c,X_SHL,u,b,ccarrier_bits(c,u,i*8,0,e->loc),e->loc);
    v=cbinary(c,X_OR,u,v,b,e->loc);
  }
  if(off)v=cbinary(c,X_SHR,u,v,ccarrier_bits(c,u,off,0,e->loc),e->loc);
  if(bytes>16){
    /* A packed field can start inside a byte and continue past the 128-bit
       carrier. Since width<=128 and off<8, only the next byte contributes. */
    CV q=cptroff(c,p,cint(c,c->i64,16,e->loc),e->loc);
    CV hi=ccast(c,&byte,cload(c,&byte,q,e->loc),u,e->loc);
    v=cbinary(c,X_OR,u,v,
      cbinary(c,X_SHL,u,hi,ccarrier_bits(c,u,128-off,0,e->loc),e->loc),e->loc);
  }
  if(width<u->bits){
    uint64_t lo,hi;cwidth_mask(width,&lo,&hi);
    v=cbinary(c,X_AND,u,v,ccarrier_bits(c,u,lo,hi,e->loc),e->loc);
  }
  return cfield_value(c,u,v,e);
}
/* Only ordinary C storage participates. Follow the actual containing
   lvalue, including pointer pointees, rather than relying on the scalar
   member's qualifiers alone. Unknown lvalue forms remain conservative. */
static bool cfield_plain_storage(const Expr *e){
  for(unsigned depth=0;e&&depth<32;depth++){
    if(!e->type||e->type->is_volatile||e->type->is_atomic||e->type->address_space)
      return false;
    switch(e->kind){
    case X_VAR:case X_INIT_LIST:return true;
    case X_FIELD:e=e->a;continue;
    case X_DEREF:case X_INDEX:{
      const Expr *ptr=e->a;
      Type *p=ptr?ptr->type:NULL;
      if(!p||!p->base||p->base->is_volatile||p->base->is_atomic||
         p->address_space||p->base->address_space)return false;
      /* Array decay can lose the containing aggregate's qualifiers.
         Follow the original array lvalue and explicit address-of rather
         than relying on the resulting pointer type alone. */
      if(ptr->kind==X_CAST){
        if(!ptr->a||!ptr->a->type||ptr->a->type->kind!=TY_ARRAY)return false;
        e=ptr->a;continue;
      }
      if(ptr->kind==X_ADDR){e=ptr->a;continue;}
      /* These are pointer values read or returned directly. Pointer
         arithmetic, conditional and comma expressions can hide a decay
         from qualified array storage; leave those unknown paths alone. */
      return ptr->kind==X_VAR||ptr->kind==X_FIELD||
             ptr->kind==X_INDEX||ptr->kind==X_DEREF||ptr->kind==X_CALL;
    }
    default:return false;
    }
  }
  return false;
}
static CV cwrite(CL *c,const Expr *lhs,CV p,CV v){
  if(lhs->type->kind==TY_VECTOR&&lhs->type->is_volatile)
    fe_error(lhs->loc,"native volatile V4SF accesses are not implemented");
  if(lhs->kind==X_FIELD&&lhs->field->bit_width){
    unsigned w=lhs->field->bit_width,off=lhs->field->bit_offset;
    bool wide=w>64||off+w>64;
    Type *u=wide?fe_integer(128,true,6):c->u64;
    uint64_t mlo,mhi;cwidth_mask(w,&mlo,&mhi);cbits_shift_left(&mlo,&mhi,off);
    Type byte=*c->u8;SrcLoc l=lhs->loc;CV raw=ccast(c,lhs->type,v,u,l);
    if(lhs->type->is_volatile)byte.is_volatile=true;
    CV bits=off?cbinary(c,X_SHL,u,raw,ccarrier_bits(c,u,off,0,l),l):raw;
    CV truncated=cbinary(c,X_AND,u,bits,ccarrier_bits(c,u,mlo,mhi,l),l);
    unsigned bytes=(off+w+7)/8;
    for(unsigned i=0;i<bytes&&i<16;i++){
      uint8_t m=(uint8_t)(i<8?mlo>>(i*8):mhi>>((i-8)*8));
      /* Unpacked fields can start several bytes into their allocation
         unit. Earlier bytes have no field bits: even an unchanged RMW
         accesses bytes outside this field. The lvalue and RHS are already
         evaluated. Keep volatile/atomic/segmented access behavior intact. */
      if(!m&&(c->omit_zero_bitfield_bytes||c->trace_zero_bitfield_bytes)){
        bool plain=cfield_plain_storage(lhs);
        if(c->trace_zero_bitfield_bytes){
          FILE *f=fopen(c->trace_zero_bitfield_bytes,"a");
          if(f){
            fprintf(f,"%s %u %u %u %u %u\n",c->fn->name,l.line,w,off,i,plain);
            fclose(f);
          }
        }
        if(plain&&c->omit_zero_bitfield_bytes)continue;
      }
      CV q=cptroff(c,p,cint(c,c->i64,i,l),l);
      CV tmp=i?cbinary(c,X_SHR,u,truncated,ccarrier_bits(c,u,8*i,0,l),l):truncated;
      CV b=ccast(c,u,tmp,&byte,l);
      cfield_store_byte(c,&byte,q,b,m,l);
    }
    if(bytes>16){
      /* Bits 128.. of (value << off) belong to the byte after the carrier. */
      uint64_t elo,ehi;cwidth_mask(off+w-128,&elo,&ehi);
      unsigned char em=(unsigned char)elo;
      CV q=cptroff(c,p,cint(c,c->i64,16,l),l);
      CV src=ccast(c,u,cbinary(c,X_SHR,u,raw,ccarrier_bits(c,u,128-off,0,l),l),&byte,l);
      CV b=cbinary(c,X_AND,&byte,src,cint(c,&byte,em,l),l);
      cfield_store_byte(c,&byte,q,b,em,l);
      /* The shifted carrier alone lost the spilled high bits. Return the
         original scalar reduced to field width, not the two storage pieces
         recombined before unshifting. Never reread a volatile field. */
      cwidth_mask(w,&mlo,&mhi);
      truncated=w==u->bits?raw:cbinary(c,X_AND,u,raw,ccarrier_bits(c,u,mlo,mhi,l),l);
    }else if(off)truncated=cbinary(c,X_SHR,u,truncated,ccarrier_bits(c,u,off,0,l),l);
    return cfield_value(c,u,truncated,lhs);
  }
  unsigned tag=ctbaa_access(c,lhs);
  if(tag)ci(c,(CirInst){.op=CIR_STORE,.type=cir_type(lhs->type),.a=p,.b=v,
                       .imm=tag,.loc=lhs->loc});
  else cstore(c,lhs->type,p,v,lhs->loc);
  return v;
}
static void csan_integer(CL *c,ExprKind k,Type *x,Type *y,CV a,CV b,SrcLoc at){
  if(!(c->m->sanitizer&AIR_SAN_UNDEFINED)||!fe_is_integer(x)||!x->bits||x->bits>64||(x->bits<32&&x->rank)||fe_is_bool(x)||!a)return;
  if(y&&(!fe_is_integer(y)||!y->bits||y->bits>64))return;
  bool u=x->uns;bool wrap=c->m->sanitizer_wrapv;unsigned op=0;
  switch(k){
  case X_ADD:if(!u&&!wrap)op=AIR_UB_ADD;break;
  case X_SUB:if(!u&&!wrap)op=AIR_UB_SUB;break;
  case X_MUL:if(!u&&!wrap)op=AIR_UB_MUL;break;
  case X_NEG:if(!u&&!wrap)op=AIR_UB_NEG;break;
  case X_DIV:case X_MOD:op=AIR_UB_DIV;break;
  case X_SHL:op=AIR_UB_SHL;break;
  case X_SHR:op=AIR_UB_SHR;break;
  default:break;
  }
  if(op){unsigned flags=(u?AIR_UB_UNSIGNED:0)|(wrap?AIR_UB_WRAP:0);
    if(y){if(y->uns)flags|=AIR_UB_RIGHT_UNSIGNED;flags|=y->bits<<8;}
    cir_ubsan_check(c->m,c->f,c->block,op,x->bits,flags,a,b,at);}
}
static CV cbinary_values(CL *c,ExprKind k,Type *x,Type *y,CV a,CV b,Type *result,SrcLoc at){
  if(c->m->sanitizer&AIR_SAN_UNDEFINED)csan_integer(c,k,x,y,a,b,at);
  if((k==X_ADD||k==X_SUB)&&(cpointer(x)||cpointer(y))){
    if(cpointer(x)&&cpointer(y)){
      CV lhs=ccast(c,x,a,c->i64,at),rhs=ccast(c,y,b,c->i64,at);
      CV delta=cbinary(c,X_SUB,c->i64,lhs,rhs,at);size_t z=x->base?x->base->size:1;
      if(z>1||cvla(x->base))delta=cbinary(c,X_DIV,c->i64,delta,cextent(c,x->base,c->i64,at),at);
      return ccast(c,c->i64,delta,result,at);
    }
    if(!cpointer(x)){CV v=a;a=b;b=v;Type *t=x;x=y;y=t;}
    b=cscale(c,b,y,x->base,at);if(k==X_SUB)b=cbinary(c,X_SUB,c->i64,cint(c,c->i64,0,at),b,at);
    return cptroff(c,a,b,at);
  }
  if(k==X_SHL||k==X_SHR)b=ccast(c,y,b,x,at);
  return cbinary(c,k,x,a,b,at);
}
typedef struct { CV real,imag; } CComplexPair;
static CComplexPair ccomplex_parts_at(CL *c,Type *t,CV value,Type *component,SrcLoc l){
  if(t->kind!=TY_COMPLEX)
    return (CComplexPair){ccast(c,t,value,component,l),0};
  /* Snapshot both components immediately, with the original load qualifiers.
     The other operand may have effects; do not evaluate either twice. */
  Type source=*t->base;source.is_volatile|=t->is_volatile;
  CV real=cload(c,&source,value,l);
  CV addr=cptroff(c,value,cint(c,c->i64,source.size,l),l);
  CV imag=cload(c,&source,addr,l);
  return (CComplexPair){ccast(c,&source,real,component,l),ccast(c,&source,imag,component,l)};
}
/* A complex scalar compares unequal to zero if either component does.
   Read each component once, including volatile objects. Do not compare
   the address of the CIR's aggregate-shaped representation to zero. */
static CV ccomplex_truth(CL *c,Type *src,CV value,Type *to,SrcLoc at){
  if(src->is_atomic)fe_error(at,"native atomic complex operation is not implemented");
  Type *component=src->base;
  if(component->bits!=32&&component->bits!=64&&component->bits!=80)
    fe_error(at,"native complex truth component width is not implemented");
  CComplexPair parts=ccomplex_parts_at(c,src,value,component,at);
  CV zero=cfloat(c,component,0,at);
  CV real=cbinary(c,X_NE,component,parts.real,zero,at);
  CV imag=cbinary(c,X_NE,component,parts.imag,zero,at);
  return ccast(c,c->sint,cbinary(c,X_OR,c->sint,real,imag,at),to,at);
}
static CComplexPair ccomplex_parts(CL *c,const Expr *e,Type *component){
  CV value=cexpr(c,e);
  return ccomplex_parts_at(c,e->type,value,component,e->loc);
}
static void ccomplex_store(CL *c,Type *t,CV p,CComplexPair x,SrcLoc l){
  Type component=*t->base;component.is_volatile|=t->is_volatile;
  cstore(c,&component,p,x.real,l);
  cstore(c,&component,cptroff(c,p,cint(c,c->i64,component.size,l),l),x.imag,l);
}
static CV ccomplex_temporary(CL *c,Type *t,CComplexPair x,SrcLoc l){
  CV value=ctmp(c,t,l);
  ccomplex_store(c,t,value,x,l);
  return value;
}
static const char *ccomplex_mul_symbol(Type *component,SrcLoc l){
  switch(component->bits){
  case 32:return "__mulsc3";
  case 64:return "__muldc3";
  case 80:return "__mulxc3";
  default:fe_error(l,"native complex multiplication component width is not implemented");
  }
}
static CV ccomplex_multiply(CL *c,Type *t,CComplexPair a,CComplexPair b,SrcLoc l){
  Type *component=t->base;
  const char *symbol=ccomplex_mul_symbol(component,l);
  if(!a.imag||!b.imag){
    /* C keeps the real operand in the real domain. In particular do not
       compute an artificial (infinity * zero) cross term anywhere. */
    CComplexPair z=a.imag?a:b;
    CV real=a.imag?b.real:a.real;
    CComplexPair prod={
      cbinary(c,X_MUL,component,z.real,real,l),
      cbinary(c,X_MUL,component,z.imag,real,l)
    };
    return ccomplex_temporary(c,t,prod,l);
  }
  /* Use the target's compiler-runtime ABI, including NaN/Inf recovery
     rather than the incomplete four-multiply formula alone. No external
     frontend compiles these operands. The hosted link supplies libgcc. */
  CirCall *call=cir_call_alloc(4,0,true);
  call->args[0]=a.real;call->args[1]=a.imag;call->args[2]=b.real;call->args[3]=b.imag;
  for(unsigned n=0;n<4;n++)call->arg_types[n]=cir_type(component);
  return ci(c,(CirInst){.op=CIR_CALL,.type=cir_type(t),.loc=l,
    .sym=symbol,.call=call});
}
static CV cposit_call(CL *c,const char *symbol,Type *result,CV *args,
                      Type **types,unsigned n,SrcLoc at){
  CirCall *call=cir_call_alloc(n,0,true);
  for(unsigned i=0;i<n;i++){call->args[i]=args[i];call->arg_types[i]=cir_type(types[i]);}
  cir_add_visibility(c->m,(CirVisibility){symbol,FE_VIS_HIDDEN,false},at);
  return ci(c,(CirInst){.op=CIR_CALL,.type=cir_type(result),.loc=at,.sym=symbol,.call=call});
}
static CV cposit_truth(CL *c,Type *s,CV v,SrcLoc at){
  CV zero=cint(c,s,0,at), nar=cint(c,s,UINT64_C(1)<<(s->bits-1),at);
  CV nonzero=cbinary(c,X_NE,c->sint,v,zero,at);
  CV not_nar=cbinary(c,X_NE,c->sint,v,nar,at);
  return cbinary(c,X_AND,c->sint,nonzero,not_nar,at);
}
/* Keep the wide helper's exact conversion, then clip to the actual
 * destination range before narrowing. Blend using a full-width 0/-1 mask
 * so the extra bounds do not introduce new control-flow edges. */
static CV cposit_bound_int(CL *c,Type *wide,CV v,uint64_t limit,
                           ExprKind cmp,SrcLoc at){
  CV bound=cint(c,wide,limit,at);
  CV outside=cbinary(c,cmp,c->sint,v,bound,at);
  CV bit=ccast(c,c->sint,outside,wide,at);
  CV mask=cbinary(c,X_SUB,wide,cint(c,wide,0,at),bit,at);
  CV delta=cbinary(c,X_XOR,wide,v,bound,at);
  return cbinary(c,X_XOR,wide,v,cbinary(c,X_AND,wide,delta,mask,at),at);
}
#define CPOSIT_SYM(op) (s->bits==32?C23_POSIT_RT_SYMBOL(32,op):C23_POSIT_RT_SYMBOL(64,op))
#define CPOSIT_TSYM(op) (t->bits==32?C23_POSIT_RT_SYMBOL(32,op):C23_POSIT_RT_SYMBOL(64,op))
static CV cposit_cast(CL *c,Type *s,CV v,Type *t,SrcLoc at){
  if(s==t)return v;
  if(s->kind==TY_POSIT&&t->kind==TY_POSIT&&s->bits==t->bits)return v;
  if(s->kind==TY_POSIT&&fe_is_bool(t))return cposit_truth(c,s,v,at);
  if(s->kind==TY_POSIT&&t->kind==TY_POSIT){
    const char *symbol=t->bits==32?C23_POSIT_RT_SYMBOL(32,from_posit64)
                                  :C23_POSIT_RT_SYMBOL(64,from_posit32);
    return cposit_call(c,symbol,t,&v,&s,1,at);
  }
  if(s->kind==TY_POSIT){
    if(fe_is_integer(t)){
      bool uns=t->uns||fe_is_bool(t);
      Type *wide=uns?c->u64:c->i64;
      const char *symbol=uns?CPOSIT_SYM(to_u64):CPOSIT_SYM(to_i64);
      CV w=cposit_call(c,symbol,wide,&v,&s,1,at);
      if(t->bits&&t->bits<64){
        uint64_t span=UINT64_C(1)<<(t->bits-!uns);
        w=cposit_bound_int(c,wide,w,span-1,X_GT,at);
        if(!uns)w=cposit_bound_int(c,wide,w,0-span,X_LT,at);
      }
      return ccast(c,wide,w,t,at);
    }
    if(t->kind==TY_FLOAT){
      /* x87 long double represents all Posit significand bits. */
      if(t->bits==80)return cposit_call(c,CPOSIT_SYM(to_ld),t,&v,&s,1,at);
#if AIR_POSIT_EXACT_F32
      if(s->bits==64&&t->bits==32)
        return cposit_call(c,CPOSIT_SYM(to_f32),t,&v,&s,1,at);
#endif
      /* A P32 is exact in binary64, but a P64 is not: to_f64 would round
         before the target rounds again to F32 or F80. Long double holds
         every posit exactly, so round once from it in that case. */
      if(s->bits==64&&t->bits!=64){
        Type *ld=fe_basic(TY_FLOAT,80);
        const char *symbol=CPOSIT_SYM(to_ld);
        return ccast(c,ld,cposit_call(c,symbol,ld,&v,&s,1,at),t,at);
      }
      Type *d=fe_basic(TY_FLOAT,64);
      const char *symbol=CPOSIT_SYM(to_f64);
      return ccast(c,d,cposit_call(c,symbol,d,&v,&s,1,at),t,at);
    }
  }
  if(t->kind==TY_POSIT){
    if(fe_is_integer(s)){
      bool uns=s->uns||fe_is_bool(s);
      Type *wide=uns?c->u64:c->i64;
      CV w=ccast(c,s,v,wide,at);
      const char *symbol=uns?CPOSIT_TSYM(from_u64):CPOSIT_TSYM(from_i64);
      return cposit_call(c,symbol,t,&w,&wide,1,at);
    }
    if(s->kind==TY_FLOAT){
      /* F32/F64 widen to binary64 exactly; a long double must not be
         narrowed to binary64 before the one posit rounding. */
      if(s->bits>64){
        const char *symbol=CPOSIT_TSYM(from_ld);
        return cposit_call(c,symbol,t,&v,&s,1,at);
      }
      Type *d=fe_basic(TY_FLOAT,64);
      CV w=ccast(c,s,v,d,at);
      const char *symbol=CPOSIT_TSYM(from_f64);
      return cposit_call(c,symbol,t,&w,&d,1,at);
    }
  }
  fe_error(at,"internal: invalid posit cast");
  return 0;
}
#undef CPOSIT_SYM
#undef CPOSIT_TSYM
static CV cposit_arithmetic(CL *c,Type *t,ExprKind op,CV a,CV b,SrcLoc at){
  static const char *const symbols[2][4]={
    {C23_POSIT_RT_SYMBOL(32,add), C23_POSIT_RT_SYMBOL(32,sub), C23_POSIT_RT_SYMBOL(32,mul), C23_POSIT_RT_SYMBOL(32,div)},
    {C23_POSIT_RT_SYMBOL(64,add), C23_POSIT_RT_SYMBOL(64,sub), C23_POSIT_RT_SYMBOL(64,mul), C23_POSIT_RT_SYMBOL(64,div)}
  };
  if(t->kind!=TY_POSIT||(t->bits!=32&&t->bits!=64)||(op!=X_ADD&&op!=X_SUB&&op!=X_MUL&&op!=X_DIV))
    fe_error(at,"internal: invalid typed posit arithmetic");
  const char *symbol=symbols[t->bits==64][op==X_ADD?0:op==X_SUB?1:op==X_MUL?2:3];
  CirType word=cir_type(t);
  CirCall *call=cir_call_alloc(2,0,true);
  call->args[0]=a;call->args[1]=b;
  call->arg_types[0]=call->arg_types[1]=word;
  /* A hidden undefined reference must bind in the final link, never
     through ELF interposition or the public air_posit* API. */
  cir_add_visibility(c->m,(CirVisibility){symbol,FE_VIS_HIDDEN,false},at);
  return ci(c,(CirInst){.op=CIR_CALL,.type=word,.loc=at,.sym=symbol,.call=call});
}
static CV ccomplex_compare(CL *c,const Expr *e){
  Type *x=e->a->type,*y=e->b->type;
  Type *component=fe_usual(x->kind==TY_COMPLEX?x->base:x,y->kind==TY_COMPLEX?y->base:y);
  if(component->bits!=32&&component->bits!=64&&component->bits!=80)
    fe_error(e->loc,"native complex comparison component width is not implemented");
  CComplexPair a=ccomplex_parts(c,e->a,component),b=ccomplex_parts(c,e->b,component);
  if(!a.imag)a.imag=cfloat(c,component,0,e->loc);
  if(!b.imag)b.imag=cfloat(c,component,0,e->loc);
  CV real=cbinary(c,e->kind,component,a.real,b.real,e->loc);
  CV imag=cbinary(c,e->kind,component,a.imag,b.imag,e->loc);
  /* Scalar comparisons, not bitwise representation compares: both zeros
     compare equal and either NaN makes the complete comparison unequal. */
  return cbinary(c,e->kind==X_EQ?X_AND:X_OR,c->sint,real,imag,e->loc);
}
#include "emit_cir_atomic.inc"
#include "emit_cir_memory.inc"
/* A direct call with ordinary scalar arguments cannot publish labels or
   assembler fragments in its enclosing function. A short-circuited call
   of this form need not produce even an unreachable symbol relocation. */
static bool cplain_call(const Expr *e){
  while(e->kind==X_NOT||(e->kind==X_CAST&&!e->of_type&&fe_is_integer(e->type)))
    e=e->a;
  if(e->kind!=X_CALL)return false;
  const Expr *fn=e->a;
  if(fn->kind==X_CAST||fn->kind==X_ADDR)fn=fn->a;
  if(fn->kind!=X_VAR||fn->var->kind!=V_FUNCTION)return false;
  for(const Expr *a=e->b;a;a=a->next){
    const Expr *v=a;
    /* Prototype conversions wrap even a plain source variable. A VM cast
       can contain evaluated bounds and is not one of these wrappers. */
    while(v->kind==X_CAST&&!v->of_type&&!p_is_vm(v->type))v=v->a;
    if(v->kind!=X_INT&&v->kind!=X_VAR&&v->kind!=X_FLOAT)return false;
  }
  return true;
}
/* A constant conditional is often used as a portability switch (e.g.
 * selecting an endian helper). Its live value needs no cross-block slot.
 * Only omit expression trees with no possible incoming label, assembly
 * fragment or variably-modified type. The parser already converted both
 * operands to the common result type before reaching this point. */
static bool cplain_dead_arm(const Expr *e,unsigned depth){
  if(!e||!depth)return false;
  switch(e->kind){
  case X_INT:case X_FLOAT:case X_VAR:return true;
  case X_CAST:return !e->of_type&&!p_is_vm(e->type)&&cplain_dead_arm(e->a,depth-1);
  case X_ADDR:return e->a->kind==X_VAR;
  case X_CALL:
    if(!cplain_dead_arm(e->a,depth-1))return false;
    for(const Expr *a=e->b;a;a=a->next)if(!cplain_dead_arm(a,depth-1))return false;
    return true;
  default:return false;
  }
}
/* The same predicate drives AST liveness and emission. When it succeeds
   no part of the call expression is placed in the enclosing function. */
static bool cshort_plain(const Expr *e){
  return (e->kind==X_LAND||e->kind==X_LOR)&&cplain_call(e->b)&&
    cstatic_truth(e->a)==(e->kind==X_LOR);
}
/* A condition can route its result straight to a successor. Only operands
   used as C values need the merge slot in cexpr. Keep the leaf truth
   conversion, e.g. for pointers, signed zero, and unordered floats. */
static void ccondition(CL *c,const Expr *e,CB yes,CB no,SrcLoc at){
  if(e->source_truth){ctest_known(c,e,cexpr(c,e),yes,no,at);return;}
  switch(e->kind){
  case X_LAND:case X_LOR:{
    bool either=e->kind==X_LOR;
    if(cshort_plain(e)){
      (void)cexpr(c,e->a); /* Keep effects of the always-evaluated operand. */
      cjump(c,either?yes:no,at);return;
    }
    CB rhs=cblock(c);
    ccondition(c,e->a,either?yes:rhs,either?rhs:no,at);
    cplace(c,rhs,e->b->loc);
    ccondition(c,e->b,yes,no,at);return;
  }
  case X_NOT:ccondition(c,e->a,no,yes,at);return;
  case X_COMMA:(void)cexpr(c,e->a);ccondition(c,e->b,yes,no,at);return;
  case X_COND:{
    /* Consume the ternary as control flow instead of materializing its
       value: each arm is tested only on its own path.  The GNU ?: form keeps
       the generic path because its true arm refers to the evaluated a. */
    if(e->integer){ctest_known(c,e,cexpr(c,e),yes,no,at);return;}
    CB mid=cblock(c),other=cblock(c);
    ccondition(c,e->a,mid,other,at);
    cplace(c,mid,at);
    ccondition(c,e->b,yes,no,at);
    cplace(c,other,at);
    ccondition(c,e->c,yes,no,at);
    return;
  }
  default:ctest_known(c,e,cexpr(c,e),yes,no,at);return;
  }
}
/* Only admit a statement/control expression with no previously computed
   temporary that a second return could otherwise need to resurrect. */
static const Expr *csetjmp_casts(const Expr *e){
  while(e&&e->kind==X_CAST&&!e->of_type&&fe_is_integer(e->type))e=e->a;
  return e&&e->kind==X_GNU_SETJMP?e:NULL;
}
static void cstatement_condition(CL *c,const Expr *e,CB yes,CB no,SrcLoc at){
  const Expr *prior=c->allowed_setjmp,*root=e;
  while(root->kind==X_NOT)root=root->a;
  c->allowed_setjmp=csetjmp_casts(root);
  if(!c->allowed_setjmp&&root->kind>=X_LT&&root->kind<=X_NE){
    if(fe_is_integer(root->b->type)&&p_is_ice(root->b))c->allowed_setjmp=csetjmp_casts(root->a);
    if(!c->allowed_setjmp&&fe_is_integer(root->a->type)&&p_is_ice(root->a))
      c->allowed_setjmp=csetjmp_casts(root->b);
  }
  ccondition(c,e,yes,no,at);c->allowed_setjmp=prior;
}
static CV cstatement_value(CL *c,const Expr *e){
  const Expr *prior=c->allowed_setjmp;
  c->allowed_setjmp=csetjmp_casts(e);
  CV value=cexpr(c,e);c->allowed_setjmp=prior;return value;
}
static void ceval_extent_operand(CL *c,const Expr *e){
  if(!e)return;
  /* Retain effects such as sizeof *p++ without reading array contents. */
  if(p_expr_is_lvalue(e))(void)caddr(c,e);
  else (void)cexpr(c,e);
}
/* Contract only a direct typed floating expression. Never chase assignments,
   casts or calls, or change the evaluation of observable accesses. */
static const Expr *cfma_unwrap(const Expr *e) {
  while(e->kind==X_CAST&&e->fp_implicit_cast)e=e->a;
  return e;
}
static bool cfma_auto_object(const Var *v) {
  return v->kind==V_OBJECT&&v->local&&!v->external&&!v->block_static&&!v->tls&&
         !fe_var_register_name(v)&&!v->type->is_volatile&&!v->type->is_atomic;
}
static bool cfma_leaf(const CL *c,const Expr *e,unsigned width) {
  e=cfma_unwrap(e);
  const Type *t=e->type;
  if(t->kind!=TY_FLOAT||t->bits!=width||t->is_volatile||t->is_atomic||t->address_space)
    return false;
  if(e->kind==X_FLOAT)return true;
  if(e->kind==X_VAR)return cfma_auto_object(e->var);
  /* The nontrapping source tier also permits plain pointer subscripts.
     Accept only an automatic pointer and automatic integer index or literal;
     no calls, casts, volatile/atomic loads, or index side effects. */
  if(c->m->fp_contract_vector&&!c->f->ms_abi&&e->kind==X_INDEX&&!e->register_compound&&
     e->a&&e->a->type->kind==TY_PTR&&!e->a->type->address_space&&e->b&&
     fe_is_integer(e->b->type)&&(e->b->kind==X_INT||
       (e->b->kind==X_VAR&&cfma_auto_object(e->b->var)))) {
    if(e->a->kind==X_VAR&&cfma_auto_object(e->a->var))return true;
    const Expr *array=e->a->kind==X_CAST?e->a->a:NULL;
    if(array&&array->kind==X_VAR&&array->type->kind==TY_ARRAY&&
       !array->type->incomplete&&!fe_vla_dimension(array->type)&&
       array->var->kind==V_OBJECT&&!array->var->tls&&!fe_var_register_name(array->var)&&
       !array->type->is_volatile&&!array->type->is_atomic&&!array->type->address_space&&
       fe_types_compatible(array->type->base,e->a->type->base,true))return true;
  }
  /* Preserve scalar contraction when SLP is declined. Still require a
     bounded direct automatic array: no indirect, variable index or VLA. */
  if(!c->m->fp_contract_private_array||e->kind!=X_INDEX||e->register_compound||
     !e->b||e->b->kind!=X_INT||!e->a||e->a->kind!=X_CAST)return false;
  const Expr *array=e->a->a;
  if(!array||array->kind!=X_VAR||array->type->kind!=TY_ARRAY||
     !cfma_auto_object(array->var)||array->type->incomplete||
     fe_vla_dimension(array->type)||e->b->integer>=array->type->count)
    return false;
  const Type *el=array->type->base;
  return el->kind==TY_FLOAT&&el->bits==width&&!el->is_volatile&&!el->is_atomic&&!el->address_space;
}
static CV cfma_emit(CL *c,Type *t,CV a,CV b,CV z,SrcLoc loc) {
  CirType fp=cir_type(t);
  CirCall *call=cir_call_alloc(3,0,true);
  call->native_ieee_fma=true;
  call->contracted_expression=true;
  call->args[0]=a;call->args[1]=b;call->args[2]=z;
  for(unsigned j=0;j<3;j++)call->arg_types[j]=fp;
  return ci(c,(CirInst){.op=CIR_CALL,.type=fp,.loc=loc,
                       .sym=t->bits==32?"fmaf":"fma",.call=call});
}
static CV ccontract_fma(CL *c,const Expr *e) {
  if(c->inline_active||
     !(c->m->fp_contract_risc||(c->m->fp_contract&&(c->fn->x64_isa&FE_X64_FMA))))return 0;
  if(e->kind!=X_ADD&&e->kind!=X_SUB)return 0;
  Type *t=e->type;
  if(t->kind!=TY_FLOAT||(t->bits!=32&&t->bits!=64))return 0;
  const Expr *mul=cfma_unwrap(e->a),*add=cfma_unwrap(e->b);
  bool reverse=c->m->fp_contract_vector&&!c->f->ms_abi&&e->kind==X_ADD&&mul->kind!=X_MUL&&add->kind==X_MUL;
  if(reverse){const Expr *tmp=mul;mul=add;add=tmp;}
  if(mul->kind!=X_MUL||mul->type->kind!=TY_FLOAT||mul->type->bits!=t->bits||
     !cfma_leaf(c,mul->a,t->bits)||!cfma_leaf(c,mul->b,t->bits))return 0;
  bool negate=e->kind==X_SUB;
  if(add->kind==X_NEG){
    if(add->type->kind!=TY_FLOAT||add->type->bits!=t->bits)return 0;
    negate=!negate;add=add->a;
  }
  if(!cfma_leaf(c,add,t->bits))return 0;
  CV z=reverse?cexpr(c,add):0;
  CV left=cexpr(c,mul->a);
  CV right=cexpr(c,mul->b);
  if(!reverse)z=cexpr(c,add);
  if(negate)z=cv(c,CIR_NEG,t,z,0,e->loc);
  return cfma_emit(c,t,left,right,z,e->loc);
}
/* Both compared operands have already been evaluated on every path.  Reuse
   their values only when the chosen arms are precisely the same ordinary
   integer reads, with no possible side effects, conversions or address
   changes. This is not a general eager conditional or speculative load. */
static bool cminmax_same(const Expr *a,const Expr *b,unsigned depth){
  if(!a||!b||!depth||a->kind!=b->kind||a->register_compound||b->register_compound||
     a->type->is_volatile||b->type->is_volatile||a->type->is_atomic||b->type->is_atomic||
     a->type->address_space||b->type->address_space||
     !fe_types_compatible(a->type,b->type,true))return false;
  switch(a->kind){
  case X_INT:return fe_is_integer(a->type)&&a->type->bits<=64&&a->integer==b->integer;
  case X_VAR:return a->var==b->var&&cfma_auto_object(a->var)&&
      !fe_var_link_alias(a->var)&&!fe_var_asm_name(a->var);
  case X_INDEX:return a->a->type->kind==TY_PTR&&
      !a->a->type->base->is_volatile&&!a->a->type->base->is_atomic&&
      fe_is_integer(a->b->type)&&
      cminmax_same(a->a,b->a,depth-1)&&cminmax_same(a->b,b->b,depth-1);
  case X_CAST:return !a->of_type&&!b->of_type&&
      fe_types_compatible(a->type,a->a->type,true)&&
      fe_types_compatible(b->type,b->a->type,true)&&cminmax_same(a->a,b->a,depth-1);
  default:return false;
  }
}
/* Only reconsider local scalars when a small inlined helper exposes a
   complementary min/max pair. This is a profitability witness, not a
   cross-statement equivalence proof; each ternary independently proves its
   own values and effects. Do not normalize unrelated scalar conditionals. */
static const Var *cminmax_local_var(const Expr *e){
  /* The pairing test is only profitability. Identity casts on arms need
     not have identical AST shape (the actual ternary's safety test below
     is independent and stricter). */
  for(unsigned budget=4;e&&budget--;){
    if(e->kind==X_VAR)return e->var;
    if(e->kind!=X_CAST||!fe_types_compatible(e->type,e->a->type,true))break;
    e=e->a;
  }
  return NULL;
}
static bool cminmax_local_pair(const CL *c,const Expr *e){
  if(!c->inline_active)return false;
  const Expr *cond=e->a;
  const Var *t=cminmax_local_var(e->b),*f=cminmax_local_var(e->c);
  if(!t||!f||t==f)return false;
  unsigned budget=16;
  for(const Var *v=c->inline_active->fn->locals;v&&budget--;v=v->next){
    if(v->kind!=V_OBJECT||!v->initializer)continue;
    const Expr *other=v->initializer;
    while(other->kind==X_CAST&&!other->of_type&&
          fe_types_compatible(other->type,other->a->type,true))other=other->a;
    if(other->kind!=X_COND||other==e||other->a->kind!=cond->kind||
       !cminmax_same(other->a->a,cond->a,5)||!cminmax_same(other->a->b,cond->b,5))continue;
    if(cminmax_local_var(other->b)==f&&cminmax_local_var(other->c)==t)return true;
  }
  return false;
}
static CV cminmax_select(CL *c,const Expr *e){
  const Expr *cond=e->a;
  Type *t=e->type;
  if(t->kind!=TY_INT||t->bits!=32||t->size!=4||cond->source_truth||
     (cond->kind!=X_LT&&cond->kind!=X_LE&&cond->kind!=X_GT&&cond->kind!=X_GE)||
     !fe_types_compatible(t,cond->a->type,true)||!fe_types_compatible(t,cond->b->type,true))return 0;
  /* The measured benefit is an indexed map.  Do not force scalar local
     min/max branchless (e.g. PNG Paeth predictor recurrences). */
  const Expr *lhs=cond->a,*rhs=cond->b;
  while(lhs->kind==X_CAST&&!lhs->of_type&&fe_types_compatible(lhs->type,lhs->a->type,true))lhs=lhs->a;
  while(rhs->kind==X_CAST&&!rhs->of_type&&fe_types_compatible(rhs->type,rhs->a->type,true))rhs=rhs->a;
  if(lhs->kind==X_INDEX||rhs->kind==X_INDEX) {
    if(!c->m->minmax_select||c->cont==CNO||c->inline_active||
       (lhs->kind!=X_INDEX&&lhs->kind!=X_INT)||(rhs->kind!=X_INDEX&&rhs->kind!=X_INT))return 0;
  } else {
    /* Separately measured: local scalar min/max, never an arbitrary eager
       arm. Keep this off unless explicitly requested. */
    if(!c->m->minmax_local_select||lhs->kind!=X_VAR||rhs->kind!=X_VAR||
       !cminmax_local_pair(c,e))return 0;
  }
  bool forward=cminmax_same(cond->a,e->b,5)&&cminmax_same(cond->b,e->c,5);
  if(!forward&&!(cminmax_same(cond->b,e->b,5)&&cminmax_same(cond->a,e->c,5)))return 0;
  CV a=cexpr(c,cond->a),b=cexpr(c,cond->b);
  CV compare=cbinary(c,cond->kind,t,a,b,e->loc);
  return ci(c,(CirInst){.op=CIR_SELECT,.subop=CIR_SELECT_COSTED,.type=cir_type(t),.a=forward?a:b,.b=forward?b:a,.yes=compare,.loc=e->loc});
}
/* Joining the selected record bytes, rather than a private address, keeps
   the inliner escape test intact. Limit this to small fixed ordinary local
   records in private inline-hinted value helpers; no extra evaluation of
   a dead expression, volatile field, or special-ABI object. */
static bool csmall_record_cond(const CL *c,Type *t,const Expr *e){
  if(!c->m->record_select_inline||!e||e->kind!=X_COND||e->integer||!c->fn||!c->f||
     !c->fn->internal||!c->fn->inline_hint||c->inline_active||c->fn_escape_barrier||c->regions||c->active||
     c->f->ms_abi||c->f->variadic||c->f->preserve_none||c->f->has_musttail||
     t->kind!=TY_STRUCT||!t->size||t->size>16||t->align>8||
     c->f->result.kind!=CIR_AGG||c->f->result.size!=t->size||c->f->result.flags||
     (c->f->result.abi!=AIR_ABI_INTEGER&&c->f->result.abi!=(AIR_ABI_INTEGER|(AIR_ABI_INTEGER<<2)))||
     !fe_types_identical(t,c->fn->type->base)||
     !e->b||!e->c||e->b->kind!=X_VAR||e->c->kind!=X_VAR)return false;
  const Var *x=e->b->var,*y=e->c->var;
  if(!x||!y||!x->local||!y->local||x->kind!=V_OBJECT||y->kind!=V_OBJECT||
     x->cir_addr_taken||y->cir_addr_taken||x->tls||y->tls||
     fe_var_capture_slot(x)||fe_var_capture_slot(y)||fe_var_register_name(x)||fe_var_register_name(y)||
     x->type->is_volatile||y->type->is_volatile||x->type->is_atomic||y->type->is_atomic||
     x->type->address_space||y->type->address_space||
     t->is_volatile||t->is_atomic||t->address_space||t->incomplete||t->transparent_union||
     (fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))return false;
  unsigned nf=0;
  for(const Field *f=t->fields;f;f=f->next){
    const Type *ft=f->type;
    if(++nf>4||!f->name||f->pending.bit||f->pending.packed||f->bit_width||f->bit_offset||
       !ft||ft->kind!=TY_INT||ft->bits!=ft->size*8u||
       (ft->size!=1&&ft->size!=2&&ft->size!=4&&ft->size!=8)||
       ft->is_volatile||ft->is_atomic||ft->address_space)return false;
  }
  return nf!=0;
}
/* Representation-only NaN test for a value already evaluated. Avoid
   touching floating flags when the target's quiet ordered predicates
   promise not to signal even on sNaN (GCC RV64). */
static CV cquiet_nan_bits(CL *c,Type *type,CV value,SrcLoc at){
  Type scalar=*type;scalar.is_volatile=scalar.is_atomic=false;
  FeFloatShape shape=fe_float_shape(&scalar);
  CV p=ctmp(c,&scalar,at);cstore(c,&scalar,p,value,at);
  Type *word=shape.word_bits==16?fe_integer(16,true,2):
             shape.word_bits==32?fe_integer(32,true,3):c->u64;
  CV addr=shape.offset?cptroff(c,p,cint(c,c->i64,shape.offset,at),at):p;
  CV raw=cload(c,word,addr,at),emask=cint(c,word,shape.exponent,at);
  CV exponent=cbinary(c,X_AND,word,raw,emask,at);
  CV frac=cint(c,c->sint,0,at);
  if(shape.fraction){
    CV bits=cbinary(c,X_AND,word,raw,cint(c,word,shape.fraction,at),at);
    frac=cbinary(c,X_NE,word,bits,cint(c,word,0,at),at);
  }
  if(shape.low_fraction){
    CV bits=cload(c,c->u64,p,at);
    if(shape.low_fraction!=UINT64_MAX)
      bits=cbinary(c,X_AND,c->u64,bits,cint(c,c->u64,shape.low_fraction,at),at);
    frac=cbinary(c,X_OR,c->sint,frac,cbinary(c,X_NE,c->u64,bits,cint(c,c->u64,0,at),at),at);
  }
  return cbinary(c,X_AND,c->sint,cequal(c,word,exponent,emask,at),frac,at);
}
static CV cexpr(CL *c,const Expr *e){
  check_vector_value(c,e->type,e->loc);
  if(e->type->kind==TY_VECTOR&&e->type->is_volatile)
    fe_error(e->loc,"native volatile V4SF accesses are not implemented");
  Type *t=e->type;SrcLoc l=e->loc;CV a,b,p;switch(e->kind){
  case X_INT:if(t->bits>64&&e->int_bytes){uint64_t lo,hi;p_const_words(NULL,(Expr*)e,&lo,&hi);
    return ci(c,(CirInst){.op=CIR_CONST,.type=cir_type(t),.imm=lo,.hi=hi,.loc=l});}
    return cint(c,t,e->integer,l);
  case X_VLA_SIZE:
    ceval_extent_operand(c,e->a);
    return cextent(c,e->of_type,t,l);
  case X_VLA_COUNT:
    if(e->of_type->vla_star)fe_error(l,"unspecified prototype array bound cannot be evaluated");
    ceval_extent_operand(c,e->a);
    ctypeof_eval(c,fe_type_typeof_operand(e->of_type));
    return ccast(c,c->u64,cbound(c,fe_type_vla_count(e->of_type),false),t,l);
  case X_COMPLEX_VALUE:
    p=ctmp(c,t,l);
    a=cexpr(c,e->a);b=cexpr(c,e->b);
    cstore(c,t->base,p,a,l);
    cstore(c,t->base,cptroff(c,p,cint(c,c->i64,t->base->size,l),l),b,l);
    return p;
  case X_ABS:{
    /* Unsigned bit operations implement the absolute value without adding
       a signed overflow or duplicating the argument. ABS(MIN) has C UB. */
    a=cexpr(c,e->a);Type *u=fe_integer(t->bits,true,t->rank);
    CV ux=ccast(c,t,a,u,l),neg=cbinary(c,X_LT,t,a,cint(c,t,0,l),l);
    CV zero_u=cint(c,u,0,l),neg_u=ccast(c,c->sint,neg,u,l);
    CV mask=cbinary(c,X_SUB,u,zero_u,neg_u,l);
    return ccast(c,u,cbinary(c,X_SUB,u,cbinary(c,X_XOR,u,ux,mask,l),mask,l),t,l);
  }
  case X_FABS:{
    /* Clear just the sign, without quieting an sNaN or changing its payload. */
    unsigned width=t->bits;
    Type *word=width==32?fe_integer(32,true,3):width==80?fe_integer(16,true,2):c->u64;
    a=cexpr(c,e->a);p=ctmp(c,t,l);cstore(c,t,p,a,l);
    CV addr=width==80?cptroff(c,p,cint(c,c->i64,8,l),l):p;
    CV cur_w=cload(c,word,addr,l);
    CV mask_w=cint(c,word,(UINT64_C(1)<<(word->bits-1))-1,l);
    CV bits=cbinary(c,X_AND,word,cur_w,mask_w,l);
    cstore(c,word,addr,bits,l);return cload(c,t,p,l);
  }
  case X_FPCLASSIFY:{
    Type scalar=*e->a->type;scalar.is_volatile=scalar.is_atomic=false;
    const FeFloatShape s=fe_float_shape(&scalar);
    a=cexpr(c,e->a);p=ctmp(c,&scalar,l);cstore(c,&scalar,p,a,l);
    Type *word=s.word_bits==16?fe_integer(16,true,2):s.word_bits==32?fe_integer(32,true,3):c->u64;
    CV addr=s.offset?cptroff(c,p,cint(c,c->i64,s.offset,l),l):p;
    CV raw=cload(c,word,addr,l);
    CV emask=cint(c,word,s.exponent,l), ex=cbinary(c,X_AND,word,raw,emask,l);
    CV zero=cint(c,c->sint,0,l),exp_zero=cequal(c,word,ex,cint(c,word,0,l),l), exp_max=cequal(c,word,ex,emask,l);
    CV frac=zero;
    if(s.fraction){
      CV fm=cbinary(c,X_AND,word,raw,cint(c,word,s.fraction,l),l);
      CV fz=cint(c,word,0,l);
      frac=cbinary(c,X_NE,word,fm,fz,l);
    }
    if(s.low_fraction){
        CV low=cload(c,c->u64,p,l);
        if(s.low_fraction!=UINT64_MAX)low=cbinary(c,X_AND,c->u64,low,cint(c,c->u64,s.low_fraction,l),l);
        frac=cbinary(c,X_OR,c->sint,frac,cbinary(c,X_NE,c->u64,low,cint(c,c->u64,0,l),l),l);
    }
    CV nofrac=cequal(c,c->sint,frac,zero,l);
    CV tests[FE_FPCOUNT];
    tests[FE_FPNAN]=cbinary(c,X_AND,c->sint,exp_max,frac,l);
    tests[FE_FPINF]=cbinary(c,X_AND,c->sint,exp_max,nofrac,l);
    tests[FE_FPNORMAL]=cequal(c,c->sint,cbinary(c,X_OR,c->sint,exp_max,exp_zero,l),zero,l);
    tests[FE_FPSUBNORMAL]=cbinary(c,X_AND,c->sint,exp_zero,frac,l);
    tests[FE_FPZERO]=cbinary(c,X_AND,c->sint,exp_zero,nofrac,l);
    CV result=zero;
    for(unsigned j=0;j<FE_FPCOUNT;j++)if(e->fpclasses[j]){
      CV mask=cbinary(c,X_SUB,c->sint,zero,tests[j],l);
      CV code=cint(c,c->sint,e->fpclasses[j],l);
      result=cbinary(c,X_OR,c->sint,result,cbinary(c,X_AND,c->sint,mask,code,l),l);
    }
    return result;
  }
  case X_ISINF:{
    Type scalar=*e->a->type;scalar.is_volatile=scalar.is_atomic=false;
    a=cexpr(c,e->a);p=ctmp(c,&scalar,l);cstore(c,&scalar,p,a,l);
    unsigned width=scalar.bits;
    Type *word=width==32?fe_integer(32,true,3):width==80?fe_integer(16,true,2):c->u64;
    CV addr=width==80?cptroff(c,p,cint(c,c->i64,8,l),l):p, raw=cload(c,word,addr,l);
    CV sign=cbinary(c,X_SHR,word,raw,cint(c,word,word->bits-1,l),l);
    CV mag=cbinary(c,X_AND,word,raw,cint(c,word,(UINT64_C(1)<<(word->bits-1))-1,l),l);
    uint64_t pattern=width==32?UINT32_C(0x7f800000):
                     width==64?UINT64_C(0x7ff0000000000000):0x7fff;
    CV inf=cequal(c,word,mag,cint(c,word,pattern,l),l);
    if(width==80){
      CV lo_w=cload(c,c->u64,p,l),hi_bit=cint(c,c->u64,UINT64_C(1)<<63,l);
      inf=cbinary(c,X_AND,c->sint,inf,cequal(c,c->u64,lo_w,hi_bit,l),l);
    }
    CV sg=ccast(c,word,sign,c->sint,l);
    CV inf_sg=cbinary(c,X_AND,c->sint,inf,sg,l),one_s=cint(c,c->sint,1,l);
    return cbinary(c,X_SUB,c->sint,inf,cbinary(c,X_SHL,c->sint,inf_sg,one_s,l),l);
  }
  case X_SIGNBIT:{
    /* A negative zero or NaN is not less than zero. Use the sign bit of
       the value's representation; a volatile source is read only once. */
    Type scalar=*e->a->type;scalar.is_volatile=scalar.is_atomic=false;
    a=cexpr(c,e->a);p=ctmp(c,&scalar,l);cstore(c,&scalar,p,a,l);
    const FeFloatShape shape=fe_float_shape(&scalar);
    unsigned shift=shape.word_bits-1;
    Type *word=shape.word_bits==16?fe_integer(16,true,2):
               shape.word_bits==32?fe_integer(32,true,3):c->u64;
    if(shape.offset)p=cptroff(c,p,cint(c,c->i64,shape.offset,l),l);
    CV raw_w=cload(c,word,p,l),sh_w=cint(c,word,shift,l);
    return ccast(c,word,cbinary(c,X_SHR,word,raw_w,sh_w,l),t,l);
  }
  case X_FP_QUIET_CMP:{
    Type *operand=e->a->type;
    a=cexpr(c,e->a);b=cexpr(c,e->b);
    /* Both operands evaluated once. Native scalar comparisons use
       unordered-aware floating comparisons; the ordered relations
       all return false on NaN. */
    unsigned r=e->integer&~(FE_FCMP_GUARD|FE_FCMP_NAN_BITS);
    bool guarded=(e->integer&FE_FCMP_GUARD)&&r!=FE_FCMP_UNORDERED;
    CV unordered=0,dst=0;CB end=0;
    if(guarded||r==FE_FCMP_UNORDERED){
      bool raw=(e->integer&FE_FCMP_NAN_BITS)!=0;
      CV x=raw?cquiet_nan_bits(c,operand,a,l):cbinary_values(c,X_NE,operand,operand,a,a,t,l);
      CV y=raw?cquiet_nan_bits(c,operand,b,l):cbinary_values(c,X_NE,operand,operand,b,b,t,l);
      unordered=cbinary(c,X_OR,t,x,y,l);
      if(!guarded)return unordered;
      dst=ctmp(c,t,l);
      end=cblock(c);CB nan=cblock(c),ordered=cblock(c);
      cbranch(c,unordered,nan,ordered,l);cplace(c,nan,l);
      cstore(c,t,dst,cint(c,t,0,l),l);cjump(c,end,l);
      cplace(c,ordered,l);
    }
    CV result;
    if(r==FE_FCMP_LG){
      CV x=cbinary_values(c,X_LT,operand,operand,a,b,t,l);
      CV y=cbinary_values(c,X_GT,operand,operand,a,b,t,l);
      result=cbinary(c,X_OR,t,x,y,l);
    }else{
      ExprKind k=r==FE_FCMP_GT?X_GT:r==FE_FCMP_GE?X_GE:r==FE_FCMP_LT?X_LT:X_LE;
      result=cbinary_values(c,k,operand,operand,a,b,t,l);
    }
    if(guarded){
      cstore(c,t,dst,result,l);cjump(c,end,l);cplace(c,end,l);
      return cload(c,t,dst,l);
    }
    return result;
  }
  case X_ISFINITE:{
    /* Do not use a floating comparison: classifying an sNaN must not
       signal an exception. Only the integer exponent bits are relevant. */
    Type scalar=*e->a->type;scalar.is_volatile=scalar.is_atomic=false;
    a=cexpr(c,e->a);p=ctmp(c,&scalar,l);cstore(c,&scalar,p,a,l);
    Type *word=scalar.bits==32?fe_integer(32,true,3):c->u64;
    uint64_t mask=scalar.bits==32?UINT32_C(0x7f800000):UINT64_C(0x7ff0000000000000);
    if(scalar.bits==80){
      word=fe_integer(16,true,2);mask=0x7fff;
      p=cptroff(c,p,cint(c,c->i64,8,l),l);
    }
    CV all=cint(c,word,mask,l);
    CV exp=cbinary(c,X_AND,word,cload(c,word,p,l),all,l);
    return cbinary(c,X_NE,word,exp,all,l);
  }
  case X_ISNAN:{
    /* Inspect the stored IEEE representation without comparing a signaling
       NaN in the FPU. The source expression is evaluated exactly once. */
    Type *ft=e->a->type;
    unsigned width=ft->bits;
    a=cexpr(c,e->a);p=ctmp(c,ft,l);cstore(c,ft,p,a,l);
    Type *u=width==32?fe_integer(32,true,3):c->u64;
    CV word=cload(c,u,p,l);
    uint64_t mask=width==32?UINT32_C(0x7fffffff):UINT64_C(0x7fffffffffffffff);
    CV magnitude=cbinary(c,X_AND,u,word,cint(c,u,mask,l),l);
    if(width==80){
      Type *half=fe_integer(16,true,2);
      CV exp=cload(c,half,cptroff(c,p,cint(c,c->i64,8,l),l),l);
      CV all=cint(c,half,0x7fff,l);
      exp=cbinary(c,X_AND,half,exp,all,l);
      return cbinary(c,X_AND,c->sint,cequal(c,half,exp,all,l),
                     cbinary(c,X_NE,u,magnitude,cint(c,u,0,l),l),l);
    }
    uint64_t inf=width==32?UINT32_C(0x7f800000):UINT64_C(0x7ff0000000000000);
    return cbinary(c,X_GT,u,magnitude,cint(c,u,inf,l),l);
  }
  case X_FLOAT:
    return ci(c,(CirInst){.op=CIR_FCONST,.type=cir_type(t),.imm=e->integer,
        .hi=t->bits==128?e->real_hi:e->real_exponent,.loc=l});
  case X_ATOMIC:return catomic_expr(c,e);
  case X_VECTOR_MOVNTDQ:
    a=cexpr(c,e->a);b=cexpr(c,e->b);
    ci(c,(CirInst){.op=CIR_VECTOR_MOVNTDQ,.a=a,.b=b,.loc=l});return 0;
  case X_VECTOR_LANE:
    a=cexpr(c,e->a);b=e->b?cexpr(c,e->b):0;
    return ci(c,(CirInst){.op=CIR_VECTOR_LANE,.type=cir_type(t),.a=a,.b=b,
                          .imm=e->integer&0xffu,
                          .hi=(uint64_t)t->base->size|(e->integer&~UINT64_C(0xff)),.loc=l});
  case X_VECTOR_BLENDV:{
    a=cexpr(c,e->a);b=cexpr(c,e->b);p=cexpr(c,e->c);
    CirCall *bc=cir_call_alloc(1,0,true);
    bc->args[0]=p;bc->arg_types[0]=cir_type(e->c->type);
    return ci(c,(CirInst){.op=CIR_VECTOR_BLENDV,.type=cir_type(t),
                          .subop=(uint8_t)t->base->size,.a=a,.b=b,.call=bc,.loc=l});
  }
  case X_VECTOR_SPLAT:
    a=cexpr(c,e->a);
    return ci(c,(CirInst){.op=CIR_VECTOR_SPLAT,.type=cir_type(t),.a=a,
                          .imm=e->integer,.loc=l});
  case X_VECTOR_LOAD:
    a=cexpr(c,e->a);
    return ci(c,(CirInst){.op=CIR_VECTOR_MEM,.type=cir_type(t),.a=a,
                          .imm=e->integer,.loc=l});
  case X_VECTOR_STORE:
    a=cexpr(c,e->a);b=cexpr(c,e->b);
    ci(c,(CirInst){.op=CIR_VECTOR_MEM,.a=a,.b=b,.imm=e->integer,
                   .hi=e->b->type->size,.loc=l});return 0;
  case X_VECTOR_CMP:case X_VECTOR_MOVEMASK:case X_VECTOR_SHR_BYTES:case X_VECTOR_BITWISE:
    a=cexpr(c,e->a);b=e->b?cexpr(c,e->b):0;
    return ci(c,(CirInst){
      .op=e->kind==X_VECTOR_CMP?CIR_VECTOR_CMP:e->kind==X_VECTOR_MOVEMASK?CIR_VECTOR_MOVEMASK:
          e->kind==X_VECTOR_BITWISE?CIR_VECTOR_BITWISE:CIR_VECTOR_SHR_BYTES,
      .type=cir_type(t),.a=a,.b=b,.imm=e->integer,.loc=l});
  case X_VA_START:case X_VA_COPY:case X_VA_END:{
    a=cexpr(c,e->a);b=e->b?cexpr(c,e->b):0;
    CirOp op=e->kind==X_VA_START?CIR_VA_START:e->kind==X_VA_COPY?CIR_VA_COPY:CIR_VA_END;
    return ci(c,(CirInst){.op=op,.a=a,.b=b,.loc=l});
  }
  case X_VA_ARG:{
    a=cexpr(c,e->a);
    CirType *requested=fe_alloc(sizeof(*requested));
    *requested=cir_type(t);
    p=ci(c,(CirInst){.op=CIR_VA_ARG,.type=cir_type(c->ptr),.va_type=requested,.a=a,.loc=l});
    return crecord(t)?p:cload(c,t,p,l);
  }
  case X_X64_CARRY:{
    bool sub=(e->integer&16)!=0;
    const Expr *carry=e->a,*lhs=carry->next,*rhs=lhs->next,*ptr=rhs->next;
    Type *word=lhs->type;
    CV cin=cexpr(c,carry),x=cexpr(c,lhs),y=cexpr(c,rhs),dst=cexpr(c,ptr);
    CV inc=cbinary(c,X_NE,t,cin,cint(c,t,0,l),l);
    inc=ccast(c,c->sint,inc,word,l);
    CV base=cbinary(c,sub?X_SUB:X_ADD,word,x,y,l);
    CV value=cbinary(c,sub?X_SUB:X_ADD,word,base,inc,l);
    CV first=cbinary(c,X_LT,word,sub?x:base,sub?y:x,l);
    CV second=cbinary(c,X_LT,word,sub?base:value,sub?value:base,l);
    cstore(c,e->of_type,dst,value,l);
    return ccast(c,c->sint,cbinary(c,X_OR,c->sint,first,second,l),t,l);
  }
  case X_X64_WMM:{
    const FeWmmOp *w=&fe_wmm_ops[e->integer>>8];
    /* Vector expressions in CIR denote storage. Snapshot the tied first
       input before evaluating the second, so no user lvalue is modified. */
    CV dst=ctmp(c,t,l),first=cexpr(c,e->a);
    cstore(c,t,dst,first,l);
    CirAsmOperand *ops=fe_alloc(3*sizeof(*ops));
    ops[0]=(CirAsmOperand){.constraint="+x",.type=cir_type(t),.output=true,.address=dst};
    if(w->vectors==2)
      ops[1]=(CirAsmOperand){.constraint="x",.type=cir_type(e->b->type),.address=cexpr(c,e->b)};
    if(w->immediate)
      ops[w->vectors]=(CirAsmOperand){.constraint="i",.type=cir_type(c->sint),
                                      .integer_const=true,.imm=e->integer&255};
    CirAsm *op=fe_alloc(sizeof(*op));
    *op=(CirAsm){.text=w->assembly,.extended=true,.ops=ops,
                 .nops=w->vectors+w->immediate,.serial=++*c->asmserial};
    ci(c,(CirInst){.op=CIR_ASM,.asm_data=op,.loc=l});
    return dst;
  }
  case X_X64_FLAGS:{
    /* Both pairs restore the stack pointer before leaving the asm. Native
       x86 C frames allocate storage explicitly; nothing lives in a red zone. */
    bool write=e->a!=NULL;
    Type *word=fe_integer(64,true,5);
    CV value=write?cexpr(c,e->a):ctmp(c,word,l);
    CirAsmOperand *op=fe_alloc(sizeof(*op));
    *op=(CirAsmOperand){.constraint=write?"r":"=r",.type=cir_type(word),
                         .output=!write,.address=write?0:value,.value=write?value:0};
    CirAsm *a=fe_alloc(sizeof(*a));
    *a=(CirAsm){.text=write?"pushq %0\n\tpopfq":"pushfq\n\tpopq %0",
                .extended=true,.is_volatile=true,.ops=op,.nops=1,.serial=++*c->asmserial};
    fe_strpush(&a->clobbers,"memory");
    if(write)fe_strpush(&a->clobbers,"cc");
    ci(c,(CirInst){.op=CIR_ASM,.asm_data=a,.loc=l});
    return write?0:cload(c,word,value,l);
  }
  case X_X64_ROTATE:{
    /* Mask both complementary counts so zero never shifts by the width.
       Use unsigned arithmetic even when the incoming int count is negative. */
    bool right=(e->integer&4)!=0;
    Type *word=fe_integer(32,true,3);
    a=ccast(c,e->a->type,cexpr(c,e->a),word,l);
    b=ccast(c,e->b->type,cexpr(c,e->b),word,l);
    CV mask=cint(c,word,t->bits-1,l);
    CV left=cbinary(c,X_AND,word,b,mask,l);
    CV other=cbinary(c,X_AND,word,cunary(c,X_NEG,word,b,word,l),mask,l);
    left=cbinary(c,right?X_SHR:X_SHL,word,a,left,l);
    other=cbinary(c,right?X_SHL:X_SHR,word,a,other,l);
    return ccast(c,word,cbinary(c,X_OR,word,left,other,l),t,l);
  }
  case X_X64_COUNTER:{
    /* The counter read itself is volatile. EDX:EAX is the result, while
       ECX is the selector for RDPMC or an extra output for RDTSCP. */
    FeX64Counter kind=(FeX64Counter)e->integer;
    Type *word=fe_integer(32,true,3);
    CV input=e->a?cexpr(c,e->a):0;
    CV lo=ctmp(c,word,l),hi=ctmp(c,word,l);
    CirAsmOperand *ops=fe_alloc(3*sizeof(*ops));
    ops[0]=(CirAsmOperand){.constraint="=a",.type=cir_type(word),.output=true,.address=lo};
    ops[1]=(CirAsmOperand){.constraint="=d",.type=cir_type(word),.output=true,.address=hi};
    if(kind==FE_X64_RDPMC)ops[2]=(CirAsmOperand){.constraint="c",.type=cir_type(word),.value=input};
    if(kind==FE_X64_RDTSCP)ops[2]=(CirAsmOperand){.constraint="=c",.type=cir_type(word),.output=true,.address=input};
    CirAsm *a=fe_alloc(sizeof(*a));
    *a=(CirAsm){.text=kind==FE_X64_RDPMC?"rdpmc":kind==FE_X64_RDTSCP?"rdtscp":"rdtsc",
                .extended=true,.is_volatile=true,.ops=ops,.nops=kind==FE_X64_RDTSC?2:3,
                .serial=++*c->asmserial};
    ci(c,(CirInst){.op=CIR_ASM,.asm_data=a,.loc=l});
    CV lower=ccast(c,word,cload(c,word,lo,l),t,l);
    CV upper=ccast(c,word,cload(c,word,hi,l),t,l);
    upper=cbinary(c,X_SHL,t,upper,cint(c,t,32,l),l);
    return cbinary(c,X_OR,t,upper,lower,l);
  }
  case X_X64_BMI:
    a=cexpr(c,e->a);b=e->b?cexpr(c,e->b):0;
    return ci(c,(CirInst){.op=CIR_X64_BMI,.type=cir_type(t),.a=a,.b=b,.imm=e->integer,.loc=l});
  case X_X64_CRC32:
    a=cexpr(c,e->a);b=cexpr(c,e->b);
    return ci(c,(CirInst){.op=CIR_X64_CRC32,.type=cir_type(t),.a=a,.b=b,.imm=e->integer,.loc=l});
  case X_X64_PAUSE:
    ci(c,(CirInst){.op=CIR_X64_PAUSE,.loc=l});
    return 0;
  case X_PREFETCH:
    /* Preserve the address evaluation, but model the instruction itself as a
       non-faulting hint, not an opaque inline-assembly statement. */
    a=cexpr(c,e->a);
    ci(c,(CirInst){.op=CIR_PREFETCH,.a=a,.imm=e->integer,.loc=l});return 0;
  case X_CLEAR_PADDING:return cclear_padding(c,e);
  case X_MEM_BUILTIN:return cmemory_builtin(c,e);
  case X_OVERFLOW:{
    a=cexpr(c,e->a);b=cexpr(c,e->b);p=cexpr(c,e->c);
    CirCall *oc=cir_call_alloc(1,0,true);
    oc->args[0]=p;oc->arg_types[0]=cir_type(e->c->type->base);
    return ci(c,(CirInst){.op=CIR_OVERFLOW,.type=cir_type(t),.subop=(uint8_t)e->integer,
      .a=a,.b=b,.call=oc,.loc=l});
  }
  case X_STRING:return cstring(c,e);
  case X_VAR:case X_DEREF:case X_FIELD:case X_INDEX:case X_INIT_LIST:{
    if(e->kind==X_VAR&&e->var==c->unroll_index)return cint(c,t,(uint64_t)c->unroll_value,l);
    CHome *h=e->kind==X_VAR&&e->var->local?cfind_home(c,e->var):NULL;
    if(h&&h->value_only){
      if(!h->value)fe_error(l,"internal: use before direct scalar value initialization");
      return h->value;
    }
    if(e->kind==X_VAR && e->var->kind==V_GLOBAL_RSP){
      /* Snapshot the actual physical stack pointer, with AIR's stack
         scheduling barrier; it is not the address of a synthetic object. */
      CV sp=ci(c,(CirInst){.op=CIR_STACK_SAVE,.type=cir_type(c->ptr),.loc=l});
      return ccast(c,c->ptr,sp,t,l);
    }
    if(cvolatile_record(t)&&p_expr_is_lvalue(e))fe_error(l,"whole volatile struct/union reads are not implemented");
    p=e->kind==X_VAR?chome_resolved(c,e->var,h):caccess_addr(c,e);
    return t->kind==TY_ARRAY||t->kind==TY_FN||crecord(t)?p:cfield_read(c,e,p);
  }
  case X_CAST: {
    CV value=cexpr(c,e->a);
    if(e->posit_bits)return value;
    if(e->of_type)ccapture(c,e->of_type);
    Type *src=e->a->type;
    if(t->kind==TY_COMPLEX&&src->kind==TY_COMPLEX&&t->base->bits!=src->base->bits){
      if(t->is_atomic||src->is_atomic)fe_error(l,"native atomic complex precision conversion is not implemented");
      Type result=*t;result.is_volatile=false;
      CComplexPair parts=ccomplex_parts_at(c,src,value,t->base,l);
      return ccomplex_temporary(c,&result,parts,l);
    }
    if((c->m->sanitizer&AIR_SAN_UNDEFINED)&&src->kind==TY_FLOAT&&(src->bits==32||src->bits==64)&&fe_is_integer(t)&&!fe_is_bool(t)&&t->bits<=64)
      cir_ubsan_float_check(c->m,c->f,c->block,value,src->bits,t->bits,t->uns,l);
    return ccast(c,src,value,t,l);
  }
  case X_ADDR:return caddr(c,e->a);
  case X_NESTED_TYPE_REF:fe_error(l,"a nested function type reference has no materializable address");
  case X_LABEL_ADDR:return ci(c,(CirInst){.op=CIR_LABEL_ADDR,.type=cir_type(t),
    .yes=cuser(c,e->label_name,0,l),.loc=l});
  case X_FRAME_ADDRESS:case X_RETURN_ADDRESS:return ci(c,(CirInst){.op=e->kind==X_FRAME_ADDRESS?CIR_FRAME_ADDRESS:CIR_RETURN_ADDRESS,.type=cir_type(t),
    .imm=e->integer,.loc=l});
  case X_NEG:case X_NOT:case X_BNOT:{CV x=cexpr(c,e->a);if(e->kind==X_NEG)csan_integer(c,X_NEG,t,NULL,x,0,l);return cunary(c,e->kind,e->a->type,x,t,l);}
  case X_POSIT_CMP: {
    /* Posit 2022 §5.3 compares encodings as signed two's-complement
       integers of the same width, including NaR first. Evaluate the
       actual source operands before reinterpreting their bits. */
    a=cexpr(c,e->a);b=cexpr(c,e->b);
    ExprKind op=(ExprKind)e->integer;
    Type *word=e->a->type;
    if(op!=X_EQ&&op!=X_NE){
      /* Ordering is the signed integer order of the encoding words. This is
         a representation reinterpretation, never a numeric conversion: NaR
         and every finite pattern must keep its exact bits. */
      word=fe_integer(word->bits,false,word->bits==32?3:4);
      a=cv(c,CIR_CAST,word,a,0,l);
      b=cv(c,CIR_CAST,word,b,0,l);
    }
    return cbinary(c,op,word,a,b,l);
  }
  case X_POSIT_NEG:
    /* Zero is the all-zero posit of this exact format. The existing
       subtraction helper preserves canonical zero and NaR. */
    a=cexpr(c,e->a);b=cint(c,t,0,l);
    return cposit_arithmetic(c,t,X_SUB,b,a,l);
  case X_POSIT_ARITH:
    a=cexpr(c,e->a);b=cexpr(c,e->b);
    return cposit_arithmetic(c,t,(ExprKind)e->integer,a,b,l);
  case X_POSIT_STRING: {
    a=cexpr(c,e->a);
    const char *symbol=e->posit_op?C23_POSIT_RT_SYMBOL(64,string)
                                  :C23_POSIT_RT_SYMBOL(32,string);
    return cposit_call(c,symbol,t,&a,&e->a->type,1,l);
  }
  case X_POSIT_MATH: {
    const Expr *operands[3]={e->a,e->b,e->c};
    CV args[3];Type *types[3];unsigned n=0;
    for(;n<(e->posit_op==7?3u:1u);n++){
      if(!operands[n])fe_error(l,"internal: missing posit math operand");
      args[n]=cexpr(c,operands[n]);types[n]=operands[n]->type;
    }
#define CPOSIT_MATH_SYM(op) (t->bits==32?C23_POSIT_RT_SYMBOL(32,op):C23_POSIT_RT_SYMBOL(64,op))
    const char *symbol=e->posit_op==1?CPOSIT_MATH_SYM(fabs):e->posit_op==2?CPOSIT_MATH_SYM(sqrt):
      e->posit_op==3?CPOSIT_MATH_SYM(trunc):e->posit_op==4?CPOSIT_MATH_SYM(floor):
      e->posit_op==5?CPOSIT_MATH_SYM(ceil):e->posit_op==6?CPOSIT_MATH_SYM(round):
      e->posit_op==7?CPOSIT_MATH_SYM(fma):NULL;
#undef CPOSIT_MATH_SYM
    if(!symbol)fe_error(l,"internal: unknown posit math operation");
    return cposit_call(c,symbol,t,args,types,n,l);
  }
  case X_EQ:case X_NE:
    if(e->a->type->kind==TY_COMPLEX||e->b->type->kind==TY_COMPLEX)return ccomplex_compare(c,e);
    /* fall through */
  case X_MUL:
    if(t->kind==TY_COMPLEX){
      CComplexPair a=ccomplex_parts(c,e->a,t->base),b=ccomplex_parts(c,e->b,t->base);
      return ccomplex_multiply(c,t,a,b,l);
    }
    /* fall through */
  case X_ADD:case X_SUB:case X_DIV:case X_MOD:case X_SHL:case X_SHR:case X_AND:case X_XOR:case X_OR:
  case X_LT:case X_LE:case X_GT:case X_GE:
    if(e->kind==X_ADD||e->kind==X_SUB){
      CV fused=ccontract_fma(c,e);
      if(fused)return fused;
    }
    a=cexpr(c,e->a);b=cexpr(c,e->b);return cbinary_values(c,e->kind,e->a->type,e->b->type,a,b,t,l);
  case X_COMMA:cexpr(c,e->a);return cexpr(c,e->b);
  case X_GNU_SETJMP:{
    if(c->allowed_setjmp!=e)
      fe_error(l,"__builtin_setjmp requires a direct statement or controlling expression");
    CV buffer=cexpr(c,e->a);
    CB capture=cblock(c),continue_at=cblock(c);
    cjump(c,capture,l);cplace(c,capture,l);
    c->f->gnu_setjmp=true;
    CV result=ci(c,(CirInst){.op=CIR_GNU_SETJMP,.type=cir_type(t),.a=buffer,
                            .loc=l,.call_flags=CIR_CALL_RETURNS_TWICE});
    cjump(c,continue_at,l);cplace(c,continue_at,l);
    return result;
  }
  case X_GNU_LONGJMP:
    a=cexpr(c,e->a);
    ci(c,(CirInst){.op=CIR_GNU_LONGJMP,.a=a,.loc=l});
    ctrap(c,l);cplace(c,cblock(c),l);return 0;
  case X_ALLOCA:return calloca(c,e->a,l);
  case X_CALL:return ccall(c,e);
  case X_BIT_INTRINSIC:{
    a=cexpr(c,e->a);
    if(e->integer!=FE_BIT_FIRST_LEADING_ONE)
      return ci(c,(CirInst){.op=CIR_BIT_INTRINSIC,.type=cir_type(t),.loc=l,.a=a,.imm=e->integer});
    /* Count in zero-extended 64-bit chunks and subtract representation
       padding. Existing CLZ lowering intentionally returns 64 on zero. */
    Type *src=e->a->type,*word=c->u64;
    CV lo=ccast(c,src,a,word,l),word_zero=cint(c,word,0,l);
    CV clz=ci(c,(CirInst){.op=CIR_BIT_INTRINSIC,.type=cir_type(t),.loc=l,.a=lo,.imm=FE_BIT_CLZ});
    CV nz=lo;
    unsigned padded=64;
    if(src->bits>64){
      CV upper=cbinary(c,X_SHR,src,a,cint(c,src,64,l),l);
      CV hi=ccast(c,src,upper,word,l);
      CV clz_hi=ci(c,(CirInst){.op=CIR_BIT_INTRINSIC,.type=cir_type(t),.loc=l,.a=hi,.imm=FE_BIT_CLZ});
      CV hi_zero=ccast(c,c->sint,cequal(c,word,hi,word_zero,l),t,l);
      clz=cbinary(c,X_ADD,t,clz_hi,cbinary(c,X_MUL,t,hi_zero,clz,l),l);
      nz=cbinary(c,X_OR,word,hi,lo,l);
      padded=128;
    }
    CV nonzero=ccast(c,c->sint,cbinary(c,X_NE,word,nz,word_zero,l),t,l);
    CV result=cbinary(c,X_ADD,t,clz,cint(c,t,1u+src->bits-padded,l),l);
    return cbinary(c,X_MUL,t,result,nonzero,l);
  }
  case X_STMT_EXPR: {
    CRegion *outer=c->active;
    cscanregions(c,e->statements,outer);
    cstmt(c,e->statements);
    /* A jump out leaves the continuation unreachable, but enclosing
       expressions still require a well-formed CIR continuation block. */
    if(c->ended)cplace(c,cblock(c),l);
    CV result=e->a?cexpr(c,e->a):0;
    if(crecord(t)&&c->active!=outer){
      CV home=ctmp(c,t,l);
      cstore(c,t,home,result,l);
      result=home;
    }
    cclose(c,outer,l);
    return result;
  }
  case X_ASSIGN:{
    p=caccess_addr(c,e->a);
    if(!e->integer)return cwrite(c,e->a,p,cexpr(c,e->b));
    Type *ct=e->c?e->c->type:t,*rt=e->b->type;
    if(t->kind==TY_POSIT){
      a=cfield_read(c,e->a,p);b=cexpr(c,e->b);
      return cwrite(c,e->a,p,cposit_arithmetic(c,ct,(ExprKind)e->integer,a,b,l));
    }
    if(e->integer==X_MUL&&ct->kind==TY_COMPLEX){
      bool to_complex=t->kind==TY_COMPLEX;
      CV old=to_complex?p:cfield_read(c,e->a,p);
      CComplexPair a=ccomplex_parts_at(c,t,old,ct->base,l),b=ccomplex_parts(c,e->b,ct->base);
      CV product=ccomplex_multiply(c,ct,a,b,l);
      if(!to_complex)return cwrite(c,e->a,p,ccast(c,ct->base,cload(c,ct->base,product,l),t,l));
      CComplexPair converted=ccomplex_parts_at(c,ct,product,t->base,l);
      ccomplex_store(c,t,p,converted,l);
      Type result=*t;result.is_volatile=false;
      return ccomplex_temporary(c,&result,converted,l);
    }
    if(e->a->type->is_atomic){
      b=cexpr(c,e->b);
      if(!cpointer(ct)&&e->integer!=X_SHL&&e->integer!=X_SHR){b=ccast(c,rt,b,ct,l);rt=ct;}
      return catomic_update(c,e->a->type,ct,rt,p,b,(ExprKind)e->integer,false,l);
    }
    /* Compound addition is one source expression. The destination address
       has already been evaluated exactly once; preserve its original load. */
    const Expr *mul=cfma_unwrap(e->b);
    if(c->m->fp_contract_vector&&!c->f->ms_abi&&!c->inline_active&&(c->fn->x64_isa&FE_X64_FMA)&&
       e->integer==X_ADD&&t->kind==TY_FLOAT&&(t->bits==32||t->bits==64)&&
       ct->kind==TY_FLOAT&&ct->bits==t->bits&&mul->kind==X_MUL&&
       mul->type->kind==TY_FLOAT&&mul->type->bits==t->bits&&
       cfma_leaf(c,e->a,t->bits)&&cfma_leaf(c,mul->a,t->bits)&&cfma_leaf(c,mul->b,t->bits)) {
      CV old=cfield_read(c,e->a,p);
      CV left=cexpr(c,mul->a);
      CV right=cexpr(c,mul->b);
      return cwrite(c,e->a,p,cfma_emit(c,t,left,right,old,l));
    }
    a=ccast(c,e->a->type,cfield_read(c,e->a,p),ct,l);b=cexpr(c,e->b);
    if(!cpointer(ct)&&e->integer!=X_SHL&&e->integer!=X_SHR){b=ccast(c,rt,b,ct,l);rt=ct;}
    b=cbinary_values(c,(ExprKind)e->integer,ct,rt,a,b,ct,l);return cwrite(c,e->a,p,ccast(c,ct,b,t,l));
  }
  case X_PREINC:case X_PREDEC:case X_POSTINC:case X_POSTDEC:{
    p=caccess_addr(c,e->a);
    ExprKind k=e->kind==X_PREINC||e->kind==X_POSTINC?X_ADD:X_SUB;
    bool post=e->kind==X_POSTINC||e->kind==X_POSTDEC;
    if(t->kind==TY_COMPLEX){
      /* N3259: add/subtract real 1 without arithmetic or another store on
         the imaginary component. Snapshot the value, not the object's
         address, for both prefix and postfix result expressions. */
      Type *base=t->base,access=*base,result=*t;
      access.is_volatile|=t->is_volatile;
      result.is_volatile=false;
      CComplexPair old=ccomplex_parts_at(c,t,p,base,l);
      CV real=cbinary(c,k,base,old.real,cfloat(c,base,1,l),l);
      cstore(c,&access,p,real,l);
      return ccomplex_temporary(c,&result,(CComplexPair){post?old.real:real,old.imag},l);
    }
    Type *calc=fe_is_bool(t)?c->sint:t,*rhs=cpointer(t)?c->i64:calc;
    b=rhs->kind==TY_FLOAT?cfloat(c,rhs,1,l):cint(c,rhs,1,l);
    if(t->is_atomic||e->a->type->is_atomic)
      return catomic_update(c,e->a->type,calc,rhs,p,b,k,post,l);
    a=cfield_read(c,e->a,p);
    b=cbinary_values(c,k,t,rhs,a,b,t,l);b=cwrite(c,e->a,p,b);
    return post?a:b;
  }
  case X_LAND:case X_LOR:case X_COND:{
    bool logical=e->kind!=X_COND;
    if(!logical&&!e->integer&&(c->m->minmax_select||c->m->minmax_local_select)&&!c->f->ms_abi){
      CV minmax=cminmax_select(c,e);if(minmax)return minmax;
    }
    if(!logical&&!e->integer&&c->m->inline_small&&e->a->kind==X_INT&&
       (fe_is_integer(t)||t->kind==TY_PTR)){
      int truth=cstatic_truth(e->a);
      if(truth>=0&&cplain_dead_arm(truth?e->c:e->b,12))
        return cexpr(c,truth?e->b:e->c);
    }
    if(cshort_plain(e)){
      (void)cexpr(c,e->a); /* left-side effects always execute */
      return cint(c,t,e->kind==X_LOR,l);
    }
    /* Each intermediate && / || result is already the C int 0 or 1.
       If its only consumer is the next logical operator, branch on the
       operands instead of materializing a temporary int and converting it
       back to bool at every join. Do not lower through a source-truth hint
       or prune a source subtree that may carry effects or an entry label. */
    if(logical && c->m->logical_value_chains && !e->source_truth &&
       (e->b->kind==X_LAND||e->b->kind==X_LOR) && !e->b->source_truth &&
       !cshort_plain(e->b)){
      CV dst=ctmp(c,t,l);
      CB end=cblock(c);
      const Expr *q=e;
      while((q->kind==X_LAND||q->kind==X_LOR)&&!q->source_truth&&!cshort_plain(q)){
        bool either=q->kind==X_LOR;
        CB stop=cblock(c),rhs=cblock(c);
        ccondition(c,q->a,either?stop:rhs,either?rhs:stop,q->loc);
        cplace(c,stop,q->loc);
        cstore(c,t,dst,cint(c,t,either,q->loc),q->loc);
        cjump(c,end,q->loc);
        cplace(c,rhs,q->b->loc);
        q=q->b;
      }
      CV value=cexpr(c,q);
      value=ccast(c,q->type,value,c->boolean,q->loc);
      cstore(c,t,dst,ccast(c,c->boolean,value,t,q->loc),q->loc);
      cjump(c,end,q->loc);
      cplace(c,end,l);
      return cload(c,t,dst,l);
    }
    CB yes=cblock(c),no=cblock(c),end=cblock(c);
    /* A vector conditional produces a value. Merge full vectors in a
       promotable temporary instead of forcing both arms to have addresses. */
    bool vec=t->kind==TY_VECTOR&&c->m->inline_small&&!t->is_volatile&&
             (t->size==16||t->size==32);
    bool record=csmall_record_cond(c,t,e);
    Type *slot=crecord(t)&&!vec&&!record?c->ptr:t;CV dst=t->kind==TY_VOID?0:ctmp(c,slot,l);
    /* In GNU a ?: b, the condition's value is also the true result. */
    a=0;
    if(!logical&&e->integer){
      a=cexpr(c,e->a);
      ctest_known(c,e->a,a,yes,no,l);
    }else ccondition(c,e->a,yes,no,l);
    cplace(c,yes,l);
    a=e->kind==X_LOR?cint(c,t,1,l):e->kind==X_COND&&e->integer?ccast(c,e->a->type,a,e->b->type,l):cexpr(c,e->b);
    if(e->kind==X_LAND)a=ccast(c,c->boolean,ccast(c,e->b->type,a,c->boolean,l),t,l);
    if(t->kind!=TY_VOID)cstore(c,slot,dst,a,l);
    cjump(c,end,l);cplace(c,no,l);
    b=e->kind==X_LAND?cint(c,t,0,l):cexpr(c,logical?e->b:e->c);
    if(e->kind==X_LOR)b=ccast(c,c->boolean,ccast(c,e->b->type,b,c->boolean,l),t,l);
    if(t->kind!=TY_VOID)cstore(c,slot,dst,b,l);
    cjump(c,end,l);cplace(c,end,l);return (vec||record)?dst:t->kind==TY_VOID?0:cload(c,slot,dst,l);
  }
  case X_ABORT:
    /* Keep the true extern call: SIGABRT semantics and freestanding
       providers belong to the target runtime, not an AIR hardware trap. */
    ci(c,(CirInst){.op=CIR_CALL,.type=cir_type(t),.sym="abort",.loc=l});
    ctrap(c,l);cplace(c,cblock(c),l);return 0;
  case X_INVALID_LITERAL:fe_error(l,"invalid compound literal reached lowering");
  case X_BRANCHLESS_CHOICE: {
    CV cond = cexpr(c, e->a);
    cond = ccast(c, e->a->type, cond, c->boolean, l);
    CV tv = cexpr(c, e->b);
    CV fv = cexpr(c, e->c);
    return ci(c, (CirInst){.op = CIR_SELECT, .type = cir_type(t),
                           .a = tv, .b = fv, .yes = cond, .loc = l});
  }
  case X_SOURCE_UNREACHABLE:
    ci(c,(CirInst){.op=CIR_SOURCE_UNREACHABLE,.loc=l});c->ended=true;
    cplace(c,cblock(c),l);return 0;
  case X_UNREACHABLE:
    ci(c,(CirInst){.op=CIR_UNREACHABLE,.subop=e->integer?1:0,.loc=l});
    c->ended=true;cplace(c,cblock(c),l);return 0;
  default:fe_error(l,"unsupported expression kind %d in direct C IR",e->kind);
  }
}
