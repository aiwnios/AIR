/* Translate typed C initializers into relocation-bearing target data. This
   layer neither emits instructions nor knows about a particular object writer. */
#include "static_image.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

typedef struct {const Expr *plus,*minus;uint64_t bias;} Address;
static bool same(const Expr *a,const Expr *b){
    if(a==b)return true;
    if(!a||!b||a->kind!=b->kind)return false;
    if(a->kind==X_VAR)return a->var==b->var;
    if(a->kind==X_LABEL_ADDR)return a->var==b->var && strcmp(a->label_name,b->label_name)==0;
    return false;
}
static bool pointer(Type *t){return t->kind==TY_PTR||t->kind==TY_ARRAY||t->kind==TY_FN;}
static bool symbol(Address x){return x.plus||x.minus;}
static size_t pointer_stride(Type *t){
    Type *base=t->base;
    return base->kind==TY_FN||base->kind==TY_VOID?1:base->size;
}
static bool address(Expr *e,bool object,Address *v);
bool fe_static_address_truth(Expr *e,bool *out){
    if(!pointer(e->type)&&e->type->kind!=TY_NULLPTR)return false;
    /* A null pointer conversion is not an integer constant expression, even
       when the converted integer is one. Strip only pointer conversions. */
    Expr *base=e;
    while(base->kind==X_CAST&&pointer(base->type))base=base->a;
    if(base->kind==X_INT&&base->type->kind==TY_NULLPTR){*out=false;return true;}
    if(p_is_ice(base)){*out=p_const_truth(NULL,base);return true;}
    Address cond={0};
    if(!address(e,false,&cond)||cond.minus)return false;
    if(!cond.plus){*out=cond.bias!=0;return true;}
    /* A definition in this unit provides storage. An undefined ELF
       declaration may be weak; don't assume its address is non-null. */
    if(cond.plus->kind==X_VAR&&!cond.plus->var->defined)return false;
    *out=true;return true;
}
static bool constant_condition(Expr *e,bool *out){
    if(p_is_ice(e)||e->type->kind==TY_FLOAT||e->type->kind==TY_COMPLEX){
        *out=p_const_truth(NULL,e);return true;
    }
    return fe_static_address_truth(e,out);
}
static bool address(Expr *e,bool object,Address *v){
    switch(e->kind){
    case X_ADDR:return address(e->a,true,v);
    case X_DEREF:if(!object && e->type->kind!=TY_ARRAY && e->type->kind!=TY_FN)return false;
        return address(e->a,false,v);
    case X_CAST:return address(e->a,false,v);
    case X_VAR:
        if(!object && e->type->kind!=TY_FN && e->type->kind!=TY_ARRAY)return false;
        if(e->var->local)fe_nonconstant(e->loc,"static initializer refers to automatic object");
        *v=(Address){.plus=e};return true;
    case X_STRING:case X_LABEL_ADDR:*v=(Address){.plus=e};return true;
    case X_FIELD:
        if(!object&&e->type->kind!=TY_ARRAY)return false;
        if(!address(e->a,true,v))return false;
        v->bias+=e->field->offset;return true;
    case X_INDEX:
        if(!object&&e->type->kind!=TY_ARRAY)return false;
        if(!p_is_ice(e->b)||!address(e->a,false,v))return false;
        v->bias+=p_const(NULL,e->b)*e->type->size;return true;
    case X_ADD:case X_SUB:{
        Address l={0},r={0};
        bool have_l=address(e->a,false,&l),have_r=address(e->b,false,&r);
        if(!have_l&&!have_r)return false;
        if(!have_l){if(!p_is_ice(e->a))return false;l.bias=p_const(NULL,e->a);}
        if(!have_r){if(!p_is_ice(e->b))return false;r.bias=p_const(NULL,e->b);}
        if(pointer(e->a->type)&&!pointer(e->b->type))r.bias*=pointer_stride(e->a->type);
        if(pointer(e->b->type)&&!pointer(e->a->type))l.bias*=pointer_stride(e->b->type);
        if(e->kind==X_ADD){if(symbol(l)&&symbol(r))return false;
            *v=symbol(l)?l:r;v->bias=l.bias+r.bias;return true;}
        if(!symbol(r)){*v=l;v->bias-=r.bias;return true;}
        if(l.minus||r.minus||!l.plus||!r.plus)return false;
        v->bias=l.bias-r.bias;
        if(same(l.plus,r.plus)){
            if(pointer(e->a->type)&&pointer(e->b->type)){
                size_t step=pointer_stride(e->a->type);
                if(!step)fe_error(e->loc,"pointer difference of incomplete type");
                v->bias=(uint64_t)((int64_t)v->bias/(int64_t)step);
            }return true;
        }
        if(l.plus->kind!=X_LABEL_ADDR||r.plus->kind!=X_LABEL_ADDR||l.plus->var!=r.plus->var)return false;
        v->plus=l.plus;v->minus=r.plus;return true;
    }
    case X_COND:{
        bool yes;if(!constant_condition(e->a,&yes))return false;
        return address(yes?e->b:e->c,object,v);
    }
    default:return false;
    }
}
static bool static_big_endian;
void fe_static_set_big_endian(bool big){static_big_endian=big;}
static void put(unsigned char *dst,size_t bytes,uint64_t lo,uint64_t hi){
    if(!dst)return;
    for(size_t i=0;i<bytes;i++){
        unsigned char v=(unsigned char)((i<8?lo:hi)>>(8*(i%8)));
        dst[static_big_endian?bytes-1-i:i]=v;
    }
}
static void floating(unsigned char *dst,Type *t,Expr *e){
    if(t->bits==16){put(dst,2,p_short_word(NULL,e,t->float_family==FE_FLOAT_BF16),0);return;}
    if(t->bits==128){uint64_t lo,hi;p_quad_words(NULL,e,&lo,&hi);put(dst,16,lo,hi);return;}
    uint64_t bits;uint16_t raw_exp;
    if(t->bits==e->type->bits&&p_raw_real(e,&bits,&raw_exp)){
        put(dst,t->size,bits,raw_exp);return;
    }
    long double x=p_const_real(NULL,e);
    if(!dst)return;
    if(t->bits==32){float y=(float)x;uint32_t n=0;if(sizeof(y)!=4)fe_error(e->loc,"unsupported host floating format");
        memcpy(&n,&y,sizeof(n));put(dst,4,n,0);return;}
    if(t->bits==64){double y=(double)x;uint64_t n=0;if(sizeof(y)!=8)fe_error(e->loc,"unsupported host floating format");
        memcpy(&n,&y,sizeof(n));put(dst,8,n,0);return;}
    if(t->bits!=80)fe_error(e->loc,"unsupported floating object format");
    /* x86 SysV stores the explicit 64-bit significand followed by the
       biased exponent/sign; the high six bytes are ABI padding. */
    unsigned exp=0,sign=signbit(x)?0x8000:0;uint64_t mant=0;
    if(isnan(x)){exp=0x7fff;mant=UINT64_C(0xc000000000000000);}
    else if(isinf(x)){exp=0x7fff;mant=UINT64_C(1)<<63;}
    else if(x!=0){int e2=0;long double frac=frexpl(fabsl(x),&e2);
        if(e2<=-16382){mant=(uint64_t)ldexpl(frac,e2+16445);}
        else {exp=(unsigned)(e2+16382);mant=(uint64_t)ldexpl(frac,64);}
    }
    put(dst,8,mant,0);put(dst+8,2,exp|sign,0);
}
static void object(FeStaticImage *im,size_t off,Type *t,Expr *e){
    if(off>im->len || t->size>im->len-off)fe_error(e->loc,"initializer exceeds object size");
    unsigned char *dst=im->bytes?im->bytes+off:NULL;
    if(e->kind==X_STRING&&t->kind==TY_ARRAY){if(e->len>t->size)fe_error(e->loc,"string exceeds static array size");
        if(dst)memcpy(dst,e->str_bytes,e->len);
        return;}
    if(t->kind==TY_COMPLEX){
        if(e->kind==X_INIT_LIST&&!e->a)return; /* zeroed by the static image */
        Expr *re,*imag;
        if(!p_constant_complex_parts(e,&re,&imag))
            fe_nonconstant(e->loc,"aggregate initializer is not a constant object");
        object(im,off,t->base,p_convert(re,t->base));
        object(im,off+t->base->size,t->base,p_convert(imag,t->base));
        return;
    }
    if(e->kind==X_INIT_LIST){
        if(t->kind==TY_ARRAY||t->kind==TY_VECTOR){for(Expr *x=e->a;x;x=x->next){
                size_t i=fe_expr_index(x);
                if(i>=t->count)fe_error(x->loc,"excess array elements");
                object(im,off+i*t->base->size,t->base,x);}
        }else if(t->kind==TY_STRUCT||t->kind==TY_UNION){
            for(Expr *x=e->a;x;x=x->next){
                Field *f;
                if(t->kind==TY_UNION){
                    if(x!=e->a)fe_error(x->loc,"excess record members");
                    f=e->field?e->field:t->fields;
                    while(f&&fe_field_is_padding(f))f=f->next;
                }else{
                    f=t->fields;
                    size_t xi=fe_expr_index(x);
                    for(size_t k=0;k<xi&&f;k++)f=f->next;
                }
                if(!f)fe_error(x->loc,"excess record members");
                if(fe_field_is_padding(f))continue;
                if(f->bit_width){
                    uint64_t lo,hi;p_static_init_words(x,&lo,&hi);
                    for(unsigned j=0;j<f->bit_width;j++){
                        unsigned k=f->bit_offset+j,mask=1u<<(k%8);
                        size_t at=off+f->offset+k/8;if(at>=im->len)fe_error(x->loc,"invalid bit-field layout");
                        if(!im->bytes)continue;
                        if((j<64?lo:hi)&(UINT64_C(1)<<(j%64)))im->bytes[at]|=mask;
                        else im->bytes[at]&=(unsigned char)~mask;
                    }
                }else {
                    Type *member=f->type;
                    if(member->kind==TY_ARRAY&&member->incomplete)member=x->type;
                    object(im,off+f->offset,member,x);
                }
            }
        }else if(e->a){if(e->a->next)fe_error(e->loc,"excess scalar initializer");object(im,off,t,e->a);}
        return;
    }
    if(t->kind==TY_STRUCT||t->kind==TY_UNION||t->kind==TY_ARRAY||t->kind==TY_VECTOR){
        while(e->kind==X_CAST)e=e->a;
        if(e->kind==X_VAR && fe_var_initializer(e->var) && (e->var->is_constexpr || !strncmp(e->var->name,".c23.compound.",14))){
            object(im,off,t,fe_var_initializer(e->var));return;}
        fe_nonconstant(e->loc,"aggregate initializer is not a constant object");
    }
    if(t->kind==TY_FLOAT){floating(dst,t,e);return;}
    Address addr={0};
    if(address(e,false,&addr)){
        if(symbol(addr)){
            if(t->size!=8 && t->size!=4)fe_error(e->loc,"unsupported static relocation width");
            if((addr.plus&&addr.plus->kind==X_VAR&&addr.plus->var->tls)||
               (addr.minus&&addr.minus->kind==X_VAR&&addr.minus->var->tls))
                fe_nonconstant(e->loc,"thread-local address is not a static initializer constant");
            if(!im->bytes)return;
            FeStaticRef *ref=fe_alloc(sizeof(*ref));*ref=(FeStaticRef){im->references,off,t->size,(int64_t)addr.bias,addr.plus,addr.minus};
            im->references=ref;
        }else put(dst,t->size,addr.bias,0);
        return;
    }
    if(t->size>16)fe_error(e->loc,"unsupported static scalar width");
    uint64_t lo,hi;p_static_init_words(e,&lo,&hi);put(dst,t->size,lo,hi);
}
size_t fe_static_storage_size(Type *t,const Expr *e){
    size_t size=t->size;
    if(t->kind==TY_STRUCT&&e&&e->kind==X_INIT_LIST){
        size_t ordinal=0;Field *last=t->fields;
        while(last&&last->next){last=last->next;ordinal++;}
        if(last&&last->type->kind==TY_ARRAY&&last->type->incomplete){
            Expr *x=e->a;
            while(x&&fe_expr_index(x)<ordinal)x=x->next;
            if(x&&fe_expr_index(x)==ordinal){
                /* GNU ELF storage extends the nominal ABI size by the
                   initialized byte count, even if the tail starts within the
                   record's padding. The initializer writes at last->offset. */
                if(x->type->size>SIZE_MAX-size)fe_error(x->loc,"flexible array object too large");
                size+=x->type->size;
            }
        }
    }
    return size;
}
FeStaticImage fe_static_image(Type *t,Expr *e){
    size_t size=fe_static_storage_size(t,e);
    FeStaticImage im={.bytes=fe_alloc(size?size:1),.len=size};
    memset(im.bytes,0,size);
    if(e)object(&im,0,t,e);
    return im;
}
void fe_validate_static_initializer(Type *t,Expr *e){
    FeStaticImage check={.len=fe_static_storage_size(t,e)};
    if(e)object(&check,0,t,e);
}
/* No parser, allocator cleanup or emitter lives inside this boundary. A
   failed fold cannot supply a dummy numeric value to a parent operation,
   turn into a relocation, or register an anonymous static object. */
static jmp_buf *compound_check;
_Noreturn void fe_nonconstant(SrcLoc at,const char *detail){
    if(compound_check){
        fe_semantic_error(at,"initializer element is not constant: %s",detail);
        longjmp(*compound_check,1);
    }
    fe_error(at,"%s",detail);
}
bool fe_check_compound_image(Type *t,Expr *e){
    jmp_buf frame;
    jmp_buf *previous=compound_check;
    if(setjmp(frame)){
        compound_check=previous;
        return false;
    }
    compound_check=&frame;
    fe_validate_static_initializer(t,e);
    compound_check=previous;
    return true;
}
const char *fe_link_name(const Var *v){const char *an=fe_var_asm_name(v);return an?an:v->name;}

const char *cir_c_label(CirModule *m,const Var *fn,const char *label){
    (void)m;
    /* Hex escapes keep user-selected asm linkage names, punctuation, and UCN
       labels distinct without imposing host assembler naming restrictions. */
    const char *n=fe_link_name(fn);size_t a=strlen(n),b=strlen(label);
    char *s=fe_alloc(24+2*a+2*b),*tail=s;
    const char hex[]="0123456789abcdef";const char prefix[]=".Lc23_label.";
    memcpy(tail,prefix,sizeof(prefix)-1);tail+=sizeof(prefix)-1;
    for(int part=0;part<2;part++){const unsigned char *p=(const unsigned char *)(part?label:n);
        if(part)*tail++='.';
        for(;*p;p++){*tail++=hex[*p>>4];*tail++=hex[*p&15];}}
    *tail=0;return s;
}
static const char literal_prefix[]=".Lc23_string.";

static bool literal_candidate(const CirData *d){
    return d->readonly && d->internal && d->bytes &&
           !strncmp(d->name,literal_prefix,sizeof(literal_prefix)-1);
}

static size_t literal_hash(const unsigned char *p,size_t n,size_t align){
    uint64_t h=UINT64_C(14695981039346656037)^align;
    for(size_t i=0;i<n;i++)h=(h^p[i])*UINT64_C(1099511628211);
    return (size_t)(h^(h>>32));
}

/* Empty slots hold zero. Compare the complete bytes, not a C string or
   a hash alone; equal byte strings with different alignment stay distinct. */
static size_t *literal_probe(const CirModule *m,const CirLiteralIndex *ix,
                            const unsigned char *p,size_t n,size_t align){
    size_t mask=ix->cap-1, pos=literal_hash(p,n,align)&mask;
    while(ix->slots[pos]){
        const CirData *d=&m->data[ix->slots[pos]-1];
        if(d->size==n && d->align==align && !memcmp(d->bytes,p,n))break;
        pos=(pos+1)&mask;
    }
    return &ix->slots[pos];
}

static bool literal_grow(const CirModule *m,CirLiteralIndex *ix){
    if(ix->cap>SIZE_MAX/2/sizeof(*ix->slots))return false;
    size_t cap=ix->cap?2*ix->cap:32;
    size_t *next=calloc(cap,sizeof(*next));
    if(!next)return false;
    size_t *old=ix->slots,oldcap=ix->cap;
    ix->slots=next;ix->cap=cap;
    for(size_t j=0;j<oldcap;j++)if(old[j]){
        const CirData *d=&m->data[old[j]-1];
        *literal_probe(m,ix,d->bytes,d->size,d->align)=old[j];
    }
    free(old);return true;
}

/* Index *all* newly appended eligible data in source order. A caller can
   have emitted a compatible object with its own assembler spelling; the old
   linear search chose the earliest eligible object, even in that case. */
static bool literal_sync(const CirModule *m,CirLiteralIndex *ix){
    for(;ix->indexed<m->ndata;ix->indexed++){
        const CirData *d=&m->data[ix->indexed];
        if(!literal_candidate(d))continue;
        if(ix->used>=ix->cap/2 && !literal_grow(m,ix))return false;
        size_t *slot=literal_probe(m,ix,d->bytes,d->size,d->align);
        if(!*slot){*slot=ix->indexed+1;ix->used++;}
    }
    return true;
}

static const char *literal_find(const CirModule *m,const Expr *e){
    const unsigned char *bytes=(const unsigned char *)e->str_bytes;
    CirLiteralIndex *ix=m->literal_index;
    if(ix && !ix->disabled && m->ndata>=32){
        if(literal_sync(m,ix)){
            size_t id=ix->cap?*literal_probe(m,ix,bytes,e->len,e->type->align):0;
            return id?m->data[id-1].name:NULL;
        }
        /* The index is optional. Its allocation failure must not change the
           matching rule or prevent lowering when the original path works. */
        free(ix->slots);ix->slots=NULL;ix->disabled=true;
    }
    for(size_t i=0;i<m->ndata;i++){
        const CirData *d=&m->data[i];
        if(d->size==e->len && d->align==e->type->align && literal_candidate(d) &&
           !memcmp(d->bytes,bytes,e->len))return d->name;
    }
    return NULL;
}
const char *cir_string_literal(CirModule *m,const Expr *e){
    const char *found=literal_find(m,e);
    if(found)return found;
    char n[64];snprintf(n,sizeof(n),"%s%zu",literal_prefix,m->ndata);
    const char *name=fe_copy(n,strlen(n));
    cir_add_data(m,(CirData){.name=name,.size=e->len,.align=e->type->align,.internal=true,.readonly=true,.bytes=(const unsigned char *)e->str_bytes});
    return name;
}
static void validate_target(const Expr *e){
    if(e->kind==X_VAR){
        if(e->var->tls)fe_nonconstant(e->loc,"thread-local address is not a static initializer constant");
    }else if(e->kind!=X_STRING&&e->kind!=X_LABEL_ADDR)
        fe_error(e->loc,"invalid CIR data relocation target");
}
static const char *target(CirModule *m,const Expr *e){
    validate_target(e);
    if(e->kind==X_VAR)return fe_link_name(e->var);
    if(e->kind==X_STRING)return cir_string_literal(m,e);
    return cir_c_label(m,e->var,e->label_name);
}
/* Admit a constant ELF address only if its casts preserve the whole
   address. A cast through a narrow C integer needs runtime materialization. */
static bool asm_address_shape(Expr *e){
    switch(e->kind){
    case X_STRING:case X_LABEL_ADDR:return true;
    case X_VAR:return !e->var->local&&!e->var->tls;
    case X_ADDR:case X_DEREF:case X_FIELD:return asm_address_shape(e->a);
    case X_CAST:
        return (pointer(e->type)||(fe_is_integer(e->type)&&e->type->bits==64))&&asm_address_shape(e->a);
    case X_INDEX:return asm_address_shape(e->a)&&p_is_ice(e->b);
    case X_ADD:case X_SUB:
        return (asm_address_shape(e->a)&&p_is_ice(e->b))||
               (e->kind==X_ADD&&p_is_ice(e->a)&&asm_address_shape(e->b));
    default:return false;
    }
}
static bool asm_address(Expr *e,Address *a){
    return asm_address_shape(e)&&address(e,false,a)&&a->plus&&!a->minus;
}
bool fe_static_asm_addressable(Expr *e){
    Address a={0};
    return asm_address(e,&a);
}
bool cir_static_asm_address(CirModule *m,Expr *e,const char **name,int64_t *addend){
    Address a={0};
    if(!asm_address(e,&a))return false;
    *name=target(m,a.plus);*addend=(int64_t)a.bias;return true;
}
void cir_static_objects(CirModule *m,const Var *globals){
    for(const Var *v=globals;v;v=v->next){
        if(v->kind!=V_OBJECT||!v->defined||v->external||fe_var_link_alias(v))continue;
        if(v->block_static&&!v->native_live){
            /* Dropping storage must not suppress invalid static-initializer
               diagnostics or generate orphan literal/label symbols. */
            if(v->initializer){
                FeStaticImage image=fe_static_image(v->type,v->initializer);
                for(FeStaticRef *p=image.references;p;p=p->next){
                    validate_target(p->target);
                    if(p->subtract)validate_target(p->subtract);
                }
            }
            continue;
        }
        CirData d={.name=fe_link_name(v),.align=fe_vector_preferred_alignment(v->type),.size=v->type->size,.internal=v->internal,.tls=v->tls};
        d.array_object=v->type->kind==TY_ARRAY;
        Type *t=v->type;while(t->kind==TY_ARRAY)t=t->base;
        d.readonly=t->is_const||v->is_constexpr;
        const FeAttrs *va=fe_var_attrs(v);
        d.section=va?va->section:NULL;
        d.retain=va&&va->retain;
        d.weak=va&&va->weak;
        unsigned la=fe_var_link_alignment(v);
        if(la>d.align)d.align=la;
        if(v->initializer){
            FeStaticImage image=fe_static_image(v->type,v->initializer);d.bytes=image.bytes;d.size=image.len;
            size_t n=0;for(FeStaticRef *p=image.references;p;p=p->next)n++;
            CirReloc *rs=n?fe_alloc(n*sizeof(*rs)):NULL;d.relocs=rs;d.nrelocs=n;
            for(FeStaticRef *p=image.references;p;p=p->next){
                rs[--n]=(CirReloc){.offset=p->offset,.width=p->width,.symbol=target(m,p->target),.addend=p->addend,.subtract=p->subtract?target(m,p->subtract):NULL};
            }
        }
        cir_add_data(m,d);
    }
}
