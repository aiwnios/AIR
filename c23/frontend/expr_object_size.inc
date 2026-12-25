/* This is an unevaluated address/provenance query, not sizeof(*ptr).
   Do not carry the operand into CIR: it might contain calls, volatile
   reads or updates that must never execute. See GCC Object Size Checking. */
static bool bos_integer(Expr *e,FoldWord *out){
    if(!e||!fe_is_integer(e->type))return false;
    FoldWord a,b;
    switch(e->kind){
    case X_INT:*out=const_value(NULL,e);return true;
    case X_VAR:
        return e->var->is_constexpr&&!e->type->is_volatile&&
               bos_integer(e->var->initializer,out);
    case X_CAST:case X_NEG:case X_BNOT:case X_NOT:
        if(fe_expr_of_type(e)||!bos_integer(e->a,&a))return false;
        if(e->kind==X_NEG){
            FoldWord sign=fold_sign(e->type);
            if(sign&&a==truncate_to(sign,e->type))return false;
            a=0-a;
        }else if(e->kind==X_BNOT)a=~a;
        else if(e->kind==X_NOT)a=!a;
        *out=truncate_to(a,e->type);return true;
    case X_COND:
        return bos_integer(e->a,&a)&&bos_integer(a?e->b:e->c,out);
    case X_LAND:case X_LOR:
        if(!bos_integer(e->a,&a))return false;
        if((a!=0)==(e->kind==X_LOR)){*out=a!=0;return true;}
        if(!bos_integer(e->b,&b))return false;
        *out=b!=0;return true;
    default:
        return e->kind>=X_ADD&&e->kind<=X_NE&&bos_integer(e->a,&a)&&
               bos_integer(e->b,&b)&&!try_int_bin(e,a,b,out);
    }
}

static bool bos_effect_free(Expr *e,bool address){
    if(!e)return true;
    if(!address&&(e->type->is_atomic||e->type->is_volatile)&&
       e->type->kind!=TY_ARRAY&&lv(e))return false;
    FoldWord value;
    switch(e->kind){
    case X_INT:case X_FLOAT:case X_STRING:case X_VAR:case X_LABEL_ADDR:return true;
    case X_CAST:return !e->of_type&&bos_effect_free(e->a,false);
    case X_ADDR:return bos_effect_free(e->a,true);
    case X_FIELD:return bos_effect_free(e->a,true);
    case X_DEREF:case X_NEG:case X_BNOT:case X_NOT:return bos_effect_free(e->a,false);
    case X_COND:
        if(bos_integer(e->a,&value))return bos_effect_free(value?e->b:e->c,address);
        return bos_effect_free(e->a,false)&&bos_effect_free(e->b,address)&&
               bos_effect_free(e->c,address);
    case X_LAND:case X_LOR:
        if(bos_integer(e->a,&value)&&((value!=0)==(e->kind==X_LOR)))return true;
        return bos_effect_free(e->a,false)&&bos_effect_free(e->b,false);
    case X_INIT_LIST:
        for(Expr *x=e->a;x;x=x->next)if(!bos_effect_free(x,false))return false;
        return true;
    case X_INDEX:case X_COMMA:return bos_effect_free(e->a,false)&&bos_effect_free(e->b,false);
    default:
        return e->kind>=X_ADD&&e->kind<=X_NE&&bos_effect_free(e->a,false)&&
               bos_effect_free(e->b,false);
    }
}

/* Keep alternative paths distinct until offsets and member selections
   have been applied to each, then choose the minimum or maximum. All
   quantities are target byte offsets, never host pointer arithmetic. */
typedef struct BosObject BosObject;
struct BosObject {
    BosObject *next;
    Var *var;
    bool whole_unknown;
    uint64_t whole,pos,lo,hi;
};
typedef struct {BosObject *head,*tail;} BosPaths;

static BosPaths bos_pointer(Expr *,bool);
static bool bos_runtime_extent(Type *t){
    for(;t->kind==TY_ARRAY;t=t->base)if(fe_type_vla_count(t))return true;
    return false;
}
static BosPaths bos_root(Expr *e,Var *v){
    if(e->type->incomplete||e->type->kind==TY_VOID||e->type->kind==TY_FN||
       bos_runtime_extent(e->type))return (BosPaths){0};
    uint64_t n=v?fe_static_storage_size(e->type,v->initializer):e->type->size;
    BosObject *o=fe_alloc(sizeof(*o));
    *o=(BosObject){.var=v,.whole=n,.hi=n};
    return (BosPaths){o,o};
}

/* Offsets may be signed 128-bit values. Only convert after bounding the
   magnitude, so neither negative nor huge unsigned indices wrap. */
static BosPaths bos_offset(BosPaths base,Expr *index,Type *element,bool subtract){
    FoldWord mag;
    if(!base.head||!bos_integer(index,&mag)||bos_runtime_extent(element))return (BosPaths){0};
    bool negative=(mag&fold_sign(index->type))!=0;
    if(negative)mag=0-mag;
    negative^=subtract;
    unsigned width=element->kind==TY_VOID||element->kind==TY_FN?1:element->size;
    if(!width||mag>UINT64_MAX/width)return (BosPaths){0};
    uint64_t bytes=(uint64_t)mag*width;
    for(BosObject *o=base.head;o;o=o->next){
        if(negative){
            if(bytes>o->pos)return (BosPaths){0};
            o->pos-=bytes;
        }else{
            if(bytes>UINT64_MAX-o->pos)return (BosPaths){0};
            o->pos+=bytes;
        }
    }
    return base;
}
static uint64_t bos_flex_size(BosObject *o,Expr *e){
    /* A statically defined top-level object's GNU tail initializer fixes
       its real storage and member length. A pointer to the same type does
       not, and padding after an uninitialized tail isn't array storage. */
    Type *record=e->a->type;Field *member=e->field;
    if(!o->var||o->pos||o->var->type->fields!=record->fields)return UINT64_MAX;
    Expr *init=o->var->initializer;
    if(!init||init->kind!=X_INIT_LIST)return 0;
    size_t ordinal=0;
    for(Field *f=record->fields;f&&f!=member;f=f->next)ordinal++;
    Expr *x=init->a;
    while(x&&fe_expr_index(x)<ordinal)x=x->next;
    return x&&fe_expr_index(x)==ordinal?x->type->size:0;
}
static BosPaths bos_narrow(BosPaths base,Expr *e,bool strict){
    Type *t=e->type;
    if(bos_runtime_extent(t))return (BosPaths){0};
    for(BosObject *o=base.head;o;o=o->next){
        uint64_t delta=0,n=t->size;
        if(o->pos<o->lo||o->pos>o->hi)return (BosPaths){0};
        if(e->kind==X_FIELD){
            if(e->field->bit_width||e->a->type->size>o->hi-o->pos)return (BosPaths){0};
            if(t->incomplete){
                if(t->kind!=TY_ARRAY||e->field->next)return (BosPaths){0};
                if(o->whole_unknown)return (BosPaths){0};
                n=bos_flex_size(o,e);
                /* A real flexible array may extend to the end of known
                   backing storage, including a record's trailing padding. */
                if(strict&&e->field->offset<=o->hi-o->pos)
                    n=o->hi-o->pos-e->field->offset;
            }
            delta=e->field->offset;
        }else if(t->incomplete)return (BosPaths){0};
        if(delta>o->hi-o->pos||n>o->hi-o->pos-delta)return (BosPaths){0};
        o->pos+=delta;o->lo=o->pos;o->hi=o->pos+n;
    }
    return base;
}
static BosPaths bos_designator(Expr *e,bool strict){
    switch(e->kind){
    case X_VAR:
        if(e->var->kind==V_OBJECT)return bos_root(e,e->var);
        break;
    case X_STRING:return bos_root(e,NULL);
    case X_INIT_LIST:
        if(bos_effect_free(e,true))return bos_root(e,NULL);
        break;
    case X_DEREF:{
        BosPaths known=bos_pointer(e->a,strict);
        if(known.head||!strict||!aggregate(e->type)||e->type->incomplete||
           !bos_effect_free(e->a,false))return known;
        /* An unknown record pointer still carries the declared bounds of
           fixed members in GCC's strict mode, not the enclosing allocation. */
        BosObject *o=fe_alloc(sizeof(*o));
        *o=(BosObject){.whole_unknown=true,.hi=e->type->size};
        return (BosPaths){o,o};
    }
    case X_INDEX:return bos_offset(bos_pointer(e->a,strict),e->b,e->type,false);
    case X_FIELD:return bos_narrow(bos_designator(e->a,strict),e,strict);
    default:break;
    }
    return (BosPaths){0};
}
static bool bos_truth(Expr *e,bool *out,bool strict){
    FoldWord value;
    if(bos_integer(e,&value)){*out=value!=0;return true;}
    if(e->type->kind==TY_NULLPTR||
       (e->kind==X_CAST&&ptr(e->type)&&
        (e->a->type->kind==TY_NULLPTR||(bos_integer(e->a,&value)&&!value)))){
        *out=false;return true;
    }
    if(ptr(e->type)){
        BosPaths paths=bos_pointer(e,strict);
        if(paths.head){
            for(BosObject *o=paths.head;o;o=o->next)
                if(o->whole_unknown||o->pos>o->whole)return false;
            *out=true;return true;
        }
    }
    return false;
}
static BosPaths bos_pointer(Expr *e,bool strict){
    switch(e->kind){
    case X_ADDR:return bos_designator(e->a,strict);
    case X_CAST:
        if(e->of_type||!ptr(e->type))break;
        if(e->a->type->kind==TY_ARRAY){
            BosPaths base=bos_designator(e->a,strict);
            /* &rows[i] can walk the outer array, but after decay the
               individual row is the containing array for its elements. */
            return e->a->kind==X_INDEX||e->a->kind==X_DEREF
                ?bos_narrow(base,e->a,strict):base;
        }
        if(ptr(e->a->type))return bos_pointer(e->a,strict);
        break;
    case X_ADD:case X_SUB:
        if(ptr(e->type)&&ptr(e->a->type))
            return bos_offset(bos_pointer(e->a,strict),e->b,e->a->type->base,e->kind==X_SUB);
        break;
    case X_COMMA:
        if(bos_effect_free(e->a,false))return bos_pointer(e->b,strict);
        break;
    case X_COND:{
        bool taken;
        if(bos_truth(e->a,&taken,strict))return bos_pointer(taken?e->b:e->c,strict);
        if(!bos_effect_free(e->a,false))break;
        BosPaths yes=bos_pointer(e->b,strict),no=bos_pointer(e->c,strict);
        if(!yes.head||!no.head)break;
        yes.tail->next=no.head;return (BosPaths){yes.head,no.tail};
    }
    default:break;
    }
    return (BosPaths){0};
}
static Expr *object_size_builtin(Parser *p,Tok t){
    p_expect(p,"(");Expr *address=p_value(p_assignment(p));p_expect(p,",");
    Expr *kind=p_assignment(p);p_expect(p,")");
    FoldWord literal;
    if(!p_is_ice(kind)||(literal=const_value(p,kind))>3)
        fe_error(kind->loc,"__builtin_object_size mode must be an integer constant in [0, 3]");
    if((!ptr(address->type)&&!nullvalue(address))||
       (ptr(address->type)&&address->type->base->kind==TY_FN))
        fe_error(address->loc,"__builtin_object_size requires an object pointer");
    unsigned mode=(unsigned)literal;
    bool minimum=(mode&2)!=0,nearest=(mode&1)!=0;
    uint64_t unknown=minimum?0:UINT64_MAX;
    uint64_t result=minimum?UINT64_MAX:0;
    BosPaths paths=bos_pointer(address,p->options&&p->options->strict_flex_arrays);
    if(!paths.head)result=unknown;
    for(BosObject *o=paths.head;o;o=o->next){
        uint64_t end=nearest?o->hi:o->whole;
        if((!nearest&&o->whole_unknown)||(nearest&&o->pos<o->lo)){result=unknown;break;}
        uint64_t n=o->pos>=end?0:end-o->pos;
        if(minimum?n<result:n>result)result=n;
    }
    return integer(t.loc,usize(),result);
}
