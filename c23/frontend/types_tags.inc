static Type *tagged(Parser *p,TypeKind k,const char *name,bool defining,bool local,SrcLoc loc,Attrs *spec) {
  Type *t = name ? (local ? p_current_tag(p,name) : p_tag(p,name)) : NULL;
  bool introduced = defining || !t;
  if (introduced&&(p->constexpr_initializer_depth||p->auto_initializer_depth))
  underspecified_tag(k,name,defining,loc,"underspecified object initializer");
  bool incompatible = t && t->kind != k;
  if (incompatible) {
    if (k!=TY_ENUM||!c23(p))fe_error(loc,"tag '%s' used with a different kind",name);
    fe_semantic_error(loc,"'%s' defined as wrong kind of tag",name);
    t = NULL;
  }
  if (defining && t)for (ActiveTag *a=active_tags;a;a=a->outer)if (a->tag==t)fe_error(loc,"nested redefinition of tag '%s'",name);
  if (defining && !c23(p) && t && !t->incomplete && (k!=TY_ENUM || enum_definition(t)))fe_error(loc,"redefinition of tag '%s'",name);
  if (!t) {
    t = type_new(k,0,1);
    t->incomplete = true;
    fe_type_set_tag(t,t,name);
    t->structural_tag = c23(p);
    if (name&&!incompatible)p_bind_tag(p,name,t);
  }
  if (introduced&&spec) {
    spec->introduced_tag = t;
    spec->tag_loc = loc;
    spec->defines_tag = defining;
  }
  return t;
}
/* GNU attributes after a referenced tag may decorate the following
   declarator: "struct S __attribute__((section(...))) object". */
static void tag_declarator_attrs(Attrs *tag,Attrs *outer,bool declares_tag,bool pre_used,bool pre_retain) {
  FeAttrs *a = tag->diagnostics;
  if (declares_tag||!a)return;
  /* Only GNU attributes *after* a tag reference can mark the declarator.
     Leave the tag-keyword position and tag-only declarations to validation. */
  FeAttrs moved = {
    .loc = a->loc, .section = a->section,
    .used = a->used && !pre_used, .retain = a->retain && !pre_retain
  };
  if (!moved.section&&!moved.used&&!moved.retain)return;
  a->section = NULL;
  a->used = pre_used;
  a->retain = pre_retain;
  fe_attr_merge(&outer->diagnostics,&moved);
}
/* Parse the shared struct/union/enum prefix. Snapshot GNU tag flags
   before trailing attributes, which may instead decorate a declarator. */
static const char *tag_prefix(Parser *p,Attrs *att,Tok *start,
                              bool *pre_used,bool *pre_retain) {
  parse_attributes(p,att,false,NULL,&att->diagnostics,ALIAS_TYPE);
  *start = p_peek(p);
  const char *name = NULL;
  reject_standard_effects(p,att->standard_effect_at,EFFECT_NON_FUNCTION);
  if (start->kind==T_IDENT) {
    p_check_c23_identifier(p,*start);
    name = p_next(p).text;
  }
  *pre_used = att->diagnostics && att->diagnostics->used;
  *pre_retain = att->diagnostics && att->diagnostics->retain;
  if (gnu_attribute(p))attributes(p,att);
  return name;
}
/* Keep the authoritative layout list in declaration order. Build a sparse
   name index only for wide records, retaining unnamed fields in the ordinal
   used by designators. No entries are deleted, so an empty slot ends a probe. */
struct FieldIndex {
  size_t mask;
  FieldSlot slots[];
};
static FieldSlot *field_slot(FieldIndex *index,const char *name) {
  size_t i = fe_name_hash(name)&index->mask;
  while (index->slots[i].field && strcmp(index->slots[i].field->name,name))
  i = (i+1)&index->mask;
  return &index->slots[i];
}
const FieldSlot *p_indexed_member(FieldIndex *index,const char *name) {
  FieldSlot *slot = field_slot(index,name);
  return slot->field ? slot : NULL;
}
static FieldIndex *index_member(FieldIndex *index,Field *first,Field *f,size_t count,SrcLoc at) {
  if (count>=16 && !(count&(count-1))) {
    /* Double when half full. The index is private until the type is complete. */
    if (count>(SIZE_MAX-sizeof *index)/sizeof(FieldSlot)/4)
    fe_error(at,"too many record members");
    free(index);
    index = fe_alloc(sizeof *index+4*count*sizeof(FieldSlot));
    index->mask = 4*count-1;
    size_t i = 0;
    for (Field *old=first;old;old=old->next,++i)
    if (old->name)*field_slot(index,old->name) = (FieldSlot){old, i};
  }
  if (!f->name)return index;
  if (index) {
    FieldSlot *slot = field_slot(index,f->name);
    if (slot->field)fe_error(at,"duplicate member '%s'",f->name);
    *slot = (FieldSlot){f, count};
  } else {
    for (Field *old=first;old;old=old->next)
    if (old->name&&!strcmp(old->name,f->name))fe_error(at,"duplicate member '%s'",f->name);
  }
  return index;
}

static Type *aggregate(Parser *p,TypeKind k,Attrs *outer) {
  Attrs att = {0};
  Tok start;
  bool pre_used, pre_retain;
  const char *name = tag_prefix(p,&att,&start,&pre_used,&pre_retain);
  bool defining = eq(p_peek(p),"{");
  if (!name&&!defining)fe_error(start.loc,"expected a tag or member list");
  /* A stand-alone struct/union declaration opens a binding in this scope. */
  bool declaration = defining || eq(p_peek(p),";");
  Type *tag = tagged(p,k,name,defining,declaration,start.loc,outer);
  tag_declarator_attrs(&att,outer,declaration,pre_used,pre_retain);
  fe_attr_validate(p,att.diagnostics,defining?ATTR_TAG_DEF:declaration?ATTR_TAG_DECL:ATTR_TYPE_ONLY);
  bool repeated = defining && !tag->incomplete;
  if (declaration&&!repeated)fe_attr_merge(&fe_type_tag_ensure(tag)->attrs,att.diagnostics);
  else if (!declaration&&name)fe_attr_deprecated(p,fe_tag_attrs(tag),start);
  if (!defining)return tag;
  Type *t = repeated ? type_new(k,0,1) : tag;
  ActiveTag active = {tag, active_tags};
  active_tags = &active;
  size_t brace = p->pos;
  p_next(p);
  /* Collect member widths first: GNU permits "packed" after the closing
     brace, and it changes allocation-unit placement of preceding members. */
  FieldIndex *index = NULL;
  size_t field_count = 0;
  bool promoted = false;
  size_t endbits = 0;
  unsigned maxalign = 1, maxplacement = 1;
  Field **tail = &t->fields;
  while (!p_accept(p,"}")) {
    Tok first = p_peek(p);
    if (p->options&&p->options->gnu&&p_accept(p,";"))continue;
    if (eq(first,"_Static_assert")||eq(first,"static_assert")) {
      p_static_assertion(p);
      continue;
    }
    /* A member declaration has its own __extension__ scope, just like
       a file- or block-scope declaration. Do not mask the next member. */
    bool old_extension = p->extension_expression;
    if (eq(first,"__extension__"))p->extension_expression = true;
    FeAttrs *lead = NULL;
    Type *base = p_typespec_attrs(p,NULL,&lead);
    do {
      FeAttrs *member_attrs = NULL;
      fe_attr_merge(&member_attrs,lead);
      const char *fn = NULL;
      Type *ft = base;
      if (!eq(p_peek(p),";"))
      ft = declarator_attrs(p,base,&fn,eq(p_peek(p),":"),&member_attrs,DECL_ORDINARY);
      if (ft->kind==TY_POSIT)fe_error(first.loc,"posit record members are not supported");
      if (ft->address_space)fe_error(first.loc,"address-space-qualified record member storage is unsupported");
      bool bit = p_accept(p,":");
      uint64_t width = bit ? constant(p) : 0;
      Attrs post = {0};
      if (bit) {
        if (gnu_attribute(p))attributes(p,&post);
        fe_attr_merge(&member_attrs,post.diagnostics);
        if (post.mode.text||post.call_abi.text||post.transparent.text)
        fe_error(first.loc,"invalid GNU type attribute after bit-field width");
        const Attrs *layout = final_attrs(ft);
        if (layout->standard_align.text)
        fe_semantic_error(layout->standard_align.loc,"standard alignment specifier cannot be applied to a bit-field");
      }
      fe_attr_validate(p,member_attrs,ATTR_MEMBER);
      if (bit && (!fe_is_integer(ft) || width>ft->bits || (!width&&fn)))fe_error(first.loc,"invalid bit-field");
      /* rank == 0 denotes _BitInt, whose default sign is not
         implementation-defined. Likewise preserve the declared enum type. */
      if (bit&&p->options&&p->options->unsigned_bitfields&&ft->kind==TY_INT&&
         ft->rank&&(!ft->uns||ft->is_plain_char)&&!ft->explicit_int_sign) {
        /* A shared specifier or typedef may also declare a non-bit-field. */
        ft = clone_final_type(ft);
        ft->uns = true;
        ft->is_plain_char = false;
      }
      if (!bit && !fn && ft->kind!=TY_STRUCT && ft->kind!=TY_UNION)fe_error(first.loc,"missing member declarator");
      if (p_is_vm(ft))fe_error(first.loc,"record member cannot have variably modified type");
      bool flex = ft->kind == TY_ARRAY && ft->incomplete;
      if (ft->kind==TY_FN || (ft->incomplete&&!flex))fe_error(first.loc,"member has incomplete or function type");
      Field *f = fe_ast_alloc(sizeof *f);
      *f = (Field){
        .name = fn, .type = ft, .bit_width = (unsigned)width,
        .attrs = member_attrs
      };
      f->pending.bit = bit;
      f->pending.pack = first.pack;
      f->pending.packed = post.packed;
      /* expect_alignment accepts only zero or powers of two in unsigned range.
         Encoding zero separately retains the distinction between absent and 1. */
      if (post.alignment)f->pending.align_log_plus_1 = 1+__builtin_ctz(post.alignment);
      index = index_member(index,t->fields,f,field_count++,first.loc);
      if (!fn&&!bit)promoted = true;
      *tail = f;
      tail = &f->next;
      if (flex && (!eq(p_peek(p),";") || p->pos+1>=p->len || !eq(p->toks[p->pos+1],"}") || k==TY_UNION))fe_error(first.loc,"flexible array member must finish a structure");
    } while (p_accept(p,","));
    p_expect(p,";");
    p->extension_expression = old_extension;
  }
  if (p->options&&p->options->parse_observe)
  p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_RECORD,brace,p->pos,NULL);
  /* Promoted names require a recursive search to diagnose ambiguity. */
  if (promoted)free(index);
  else t->field_index = index;
  if (!field_count)p_pedantic(p,start.loc,k==TY_UNION?"union has no members":"struct has no members");
  if (gnu_attribute(p))parse_attributes(p,&att,true,NULL,&att.diagnostics,ALIAS_TYPE);
  fe_attr_validate(p,att.diagnostics,ATTR_TAG_DEF);
  for (Field *f=t->fields;f;f=f->next) {
    Type *ft = f->type;
    unsigned width = f->bit_width;
    const Attrs *fa = final_attrs(ft);
    /* A field's own attribute is queryable. Neither a packed containing
       record nor pragma pack decorates its individual field declarations. */
    if ((fa->packed&&!fa->type_alias)||f->pending.packed)
    fe_attr_merge(&f->attrs,&(FeAttrs){.loc=start.loc,.packed=true});
    bool packed = att.packed || fa->packed || f->pending.packed;
    unsigned a = packed ? 1 : ft->align,
        requested = fa->type_alias ? 0 : fa->alignment;
    /* Alignment of the typedef is part of the member type. Unlike an
       aligned attribute on the member itself, it does not defeat packed. */
    if (f->pending.align_log_plus_1) {
      unsigned post_alignment = 1u << (f->pending.align_log_plus_1-1);
      if (post_alignment>requested)requested = post_alignment;
    }
    if (requested>a)a = requested;
    if (f->pending.pack && f->pending.pack<a)a = f->pending.pack;
    /* The vector's preferred placement is independent of the aggregate's
       required alignment; GCC caps the whole record, not these offsets.
       Explicit packing still caps the member placement. */
    unsigned placement = a;
    if (!packed&&!f->pending.pack&&!f->pending.bit) {
      unsigned preferred = fe_vector_preferred_alignment(ft);
      if (preferred>placement)placement = preferred;
    }
    fe_field_set_alignment(f,placement);
    /* GNU pack caps member alignment, but bit-fields become consecutive
       bits even when the cap equals the natural alignment. */
    if (f->pending.pack)packed = true;
    /* On SysV x86, unnamed bit-fields reserve bits and obey the same
       allocation-unit boundaries, but do not raise aggregate alignment.
       This applies to nonzero widths in structs and unions as well. */
    if (!f->pending.bit||f->name) {
      if (a>maxalign)maxalign = a;
      if (placement>maxplacement)maxplacement = placement;
    }
    size_t startbit = k == TY_UNION ? 0 : endbits, finish;
    if (f->pending.bit) {
      /* A GNU alignment attribute moves the start of this field, not just
         the end of the record. It leaves the base type's storage unit
         intact. A pragma-pack cap applies to nonzero-width fields only. */
      unsigned storage_align = fa->unaltered_alignment && !fa->type_alias ?
      fa->unaltered_alignment : ft->align;
      size_t unit = (size_t)storage_align*8;
      if (width&&f->pending.pack&&requested>f->pending.pack)requested =
          f->pending.pack;
      if (requested)startbit = roundup(startbit,(size_t)requested*8);
      if (!width || (!packed&&startbit%unit+width>ft->size*8))startbit =
          roundup(startbit,unit);
      if (packed) {
        f->offset = startbit / 8;
        f->bit_offset = (unsigned)(startbit % 8);
      }
      else {
        f->offset = (startbit / unit)*storage_align;
        f->bit_offset = (unsigned)(startbit % unit);
      }
      finish = startbit+width;
    } else {
      /* a is the member alignment and can be as large as UINT_MAX. Compute
         the bit alignment in size_t: a*8 in 32 bits wraps to zero for
         alignments >= 2^29 and roundup() would divide by zero. */
      startbit = roundup(startbit,(size_t)placement*8);
      f->offset = startbit / 8;
      finish = startbit+(size_t)ft->size*8;
    }
    if (finish>endbits)endbits = finish;
    if (finish>((uint64_t)UINT_MAX)*8)fe_error(start.loc,"record too large");
  }
  if (att.alignment>maxalign)maxalign = att.alignment;
  if (maxalign>maxplacement)maxplacement = maxalign;
  /* Keep the layout arithmetic in 64 bits: rounding the last 4 GiB record up
     to its alignment used to wrap the 32-bit size to zero. Type.size is an
     unsigned field, so a larger object cannot be represented at all. */
  uint64_t object_bytes = roundup((endbits+7)/8,maxplacement);
  if (object_bytes>MAX_RECORD_BYTES)fe_error(start.loc,"record too large");
  t->size = (unsigned)object_bytes;
  t->bits = t->size*8;
  t->align = maxalign;
  t->incomplete = false;
  if (maxplacement>maxalign)fe_type_tag_ensure(t)->preferred_align =
      maxplacement;
  active_tags = active.outer;
  if (repeated) {
    if (!same_member_type(tag,t,true)) {
      fe_semantic_error(start.loc,"redefinition of struct or union '%s' with incompatible members",name);
      return tag;
    }
    fe_attr_merge(&fe_type_tag_ensure(tag)->attrs,att.diagnostics);
    Field *one = tag->fields, *two = t->fields;
    for (;one&&two;one=one->next,two=two->next)fe_attr_merge(&one->attrs,two->attrs);
  }
  if (att.packed)fe_attr_merge(&fe_type_tag_ensure(tag)->attrs,&(FeAttrs){.loc=start.loc,.packed=true});
  if (att.transparent.text)mark_transparent(tag,att.transparent);
  fe_reflect_record(tag,start.loc);
  complete_qualifiers(tag);
  return tag;
}
/* Keep the mathematical sign separate from the magnitude. An unsigned
   initializer at UINTMAX_MAX need not have the same sign as a signed -1;
   an implicit successor must be checked before unsigned wraparound. */
typedef unsigned __int128 EnumWide;
typedef struct {
  EnumWide mag;
  bool negative;
} EnumNumber;
static bool enum_fits(EnumNumber n,unsigned width,bool uns) {
  if (uns)return !n.negative && (width == 128
      || n.mag < ((EnumWide)1 << width));
  EnumWide half = (EnumWide)1 << (width-1);
  return n.negative ? n.mag <= half : n.mag < half;
}
static Type *enum_unqual(Type *t) {
  if (!t->is_const&&!t->is_volatile&&!t->is_atomic)return t;
  Type *u = fe_ast_alloc(sizeof(*u));
  *u = *t;
  u->is_const = u->is_volatile = u->is_atomic = false;
  return u;
}
static void enum_layout(Type *t,Type *base) {
  t->base = base;
  t->size = base->size;
  t->align = base->align;
  t->rank = base->rank;
  t->uns = base->uns;
  t->bits = base->bits;
}
static Type *enum_widen(EnumNumber n,bool uns) {
  for (unsigned rank=3;rank<=6;rank++) {
    unsigned width = rank == 3 ? 32 : rank == 6 ? 128 : 64;
    if (enum_fits(n,width,uns))return fe_integer(width,uns,rank);
  }
  return NULL;
}
static void enum_range_diagnostic(Parser *p,SrcLoc at,const char *message) {
  if (!p->options||p->extension_expression)return;
  if (p->options->pedantic_errors)fe_semantic_error(at,"%s",message);
  else if (p->options->warn_pedantic)fe_warn(at,"%s [-Wpedantic]",message);
}
typedef struct EnumBaseContext EnumBaseContext;
struct EnumBaseContext {
  EnumBaseContext *outer;
  Scope *scope;
  const char *name;
  bool nested_definition, nested_without_fixed;
};
static EnumBaseContext *enum_bases;
static void skip_enum_body(Parser *p) {
  unsigned braces = 0;
  while (p_peek(p).kind!=T_EOF&&(braces||!eq(p_peek(p),"}"))) {
    Tok skip = p_next(p);
    if (eq(skip,"{"))++braces;
    else if (eq(skip,"}"))--braces;
  }
}
static Type *enum_type(Parser *p,Attrs *outer) {
  Attrs att = {0};
  Tok start;
  bool pre_used, pre_retain;
  const char *name = tag_prefix(p,&att,&start,&pre_used,&pre_retain);
  Type *fixed = NULL;
  EnumBaseContext selecting = {
    .outer = enum_bases, .scope = p->scope, .name = name
  };
  size_t colon = p->pos;
  if (p_accept(p,":")&&(!name||p_is_type(p))) {
    if (name&&c23(p))enum_bases = &selecting;
    fixed = enum_unqual(typespec(p,NULL,NULL,false,true));
    enum_bases = selecting.outer;
    if (fixed->kind!=TY_BOOL&&(fixed->kind!=TY_INT||!fixed->rank)) {
      fe_semantic_error(start.loc,"invalid 'enum' underlying type; expected a non-bit-precise integer type");
      fixed = fe_integer(32,false,3);
    }
    p_c11_compat(p,start.loc,"ISO C does not support specifying 'enum' underlying types before C23");
  } else {
    /* A named enum in a generic association or unnamed bit-field can
       end immediately before the enclosing construct's colon. */
    p->pos = colon;
  }
  bool defining = eq(p_peek(p),"{");
  if (!defining && !name)fe_error(start.loc,"expected an enum tag or definition");
  if (defining&&name) {
    /* The outer declaration has committed to a fixed representation, but
       its base can itself contain a type definition (for example typeof).
       Record nested definitions in this scope before completing the tag. */
    for (EnumBaseContext *b=enum_bases;b;b=b->outer) {
      if (b->scope!=p->scope||strcmp(b->name,name))continue;
      b->nested_definition = true;
      if (!fixed) {
        fe_semantic_error(start.loc,"'enum' declared with but defined without fixed underlying type");
        b->nested_without_fixed = true;
      }
      break;
    }
    if (selecting.nested_definition)fe_semantic_error(start.loc,"nested redefinition of enum '%s'",name);
  }
  if (c23(p)&&defining&&name&&active_tags) {
    Type *current = p_current_tag(p,name);
    for (ActiveTag *a=active_tags;current&&current->kind==TY_ENUM&&a;a=a->outer) {
      if (a->tag!=current)continue;
      fe_semantic_error(start.loc,"nested redefinition of enum '%s'",name);
      p_next(p);
      skip_enum_body(p);
      p_expect(p,"}");
      if (gnu_attribute(p))attributes(p,&att);
      if (!current->incomplete)return current;
      /* Preserve the in-progress tag and its enumerators. A complete
         recovery type lets sizeof and similar enclosing expressions
         continue checking without finalizing that earlier definition. */
      Type *recovery = type_new(TY_ENUM,0,1);
      fe_type_set_tag(recovery,current,name);
      recovery->structural_tag = current->structural_tag;
      enum_layout(recovery,fe_integer(32,false,3));
      return recovery;
    }
  }
  if (c23(p)&&fixed&&!defining&&!eq(p_peek(p),";"))
  fe_semantic_error(start.loc,"'enum' underlying type may not be specified here");
  if (outer && fixed) {
    outer->fixed_enum_spec = true;
    outer->fixed_enum_body = defining;
  }
  /* A bare enum reference can refer outward, even without a declarator.
     A fixed forward declaration, like a definition, opens a local tag. */
  bool declaration = defining || eq(p_peek(p),";");
  Type *t = tagged(p,TY_ENUM,name,defining,defining||(fixed&&declaration),start.loc,outer);
  tag_declarator_attrs(&att,outer,declaration,pre_used,pre_retain);
  fe_attr_validate(p,att.diagnostics,defining?ATTR_TAG_DEF:declaration?ATTR_TAG_DECL:ATTR_TYPE_ONLY);
  if (declaration&&!defining)fe_attr_merge(&fe_type_tag_ensure(t)->attrs,att.diagnostics);
  else if (!declaration&&name)fe_attr_deprecated(p,fe_tag_attrs(t),start);
  EnumDef *old = enum_definition(t);
  if (selecting.nested_without_fixed) {
    /* The nested nonfixed definition already diagnosed the conflict. Keep
       its types and names available without binding the outer definition's
       enumerators a second time during recovery. */
    if (defining) {
      fe_semantic_error(p_peek(p).loc,"conflicting redefinition of enum '%s'",name);
      p_next(p);
      skip_enum_body(p);
      p_expect(p,"}");
      if (gnu_attribute(p))attributes(p,&att);
    }
    return t;
  }
  const char *conflict = NULL;
  if (defining&&!fixed&&t->enum_fixed)
  conflict = "'enum' declared with but defined without fixed underlying type";
  else if (fixed&&t->base&&!t->enum_fixed)
  conflict = "'enum' declared both with and without fixed underlying type";
  else if (fixed&&t->enum_fixed&&!same_member_type(t->base,fixed,false))
  conflict = "'enum' underlying type incompatible with previous declaration";
  if (conflict) {
    fe_semantic_error(start.loc,"%s",conflict);
    /* Keep the established tag and its enumerators intact. Finish parsing
       the mismatched declaration using a separate recovery type. */
    Type *recovery = type_new(TY_ENUM,0,1);
    fe_type_set_tag(recovery,recovery,name);
    recovery->structural_tag = c23(p);
    recovery->incomplete = true;
    t = recovery;
    old = NULL;
  }
  Type *base = fixed ? fixed : t->base ? t->base : fe_integer(32,false,3);
  EnumNumber value = {0}, down = {0}, up = {0};
  Type *integer = fe_integer(32,false,3), *previous = NULL;
  SrcLoc last = start.loc;
  bool outside_standard = false;
  if (fixed) {
    /* C23 makes the representation available inside a fixed enum body. */
    enum_layout(t,fixed);
    t->enum_fixed = true;
    t->incomplete = false;
    complete_qualifiers(t);
  }
  if (defining) {
    EnumDef *ed = fe_ast_alloc(sizeof *ed);
    *ed = (EnumDef){.tag = t, .fixed = fixed, .next = enum_defs};
    if (!old)enum_defs = ed;
    SrcLoc conflict_at = {0};
    bool recovering_range = false;
    EnumSeen seen = {0};
    ActiveTag active = {t, active_tags};
    active_tags = &active;
    if (p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_ENUM,p->pos,p->pos+1,NULL);
    p_next(p);
    do {
      if (eq(p_peek(p),"}"))break;
      Tok n = p_next(p);
      if (n.kind!=T_IDENT)fe_error(n.loc,"expected enumerator");
      if (p_c23_literal_name(p,n)) {
        fe_semantic_error(n.loc,"cannot use keyword '%s' as enumeration constant",n.text);
        fe_note(n.loc,"'%s' is a keyword with '-std=c23' onwards",n.text);
        /* Skip a malformed enum body as a unit, preserving following declarations. */
        skip_enum_body(p);
        break;
      }
      Attrs ea = {0};
      attributes(p,&ea);
      reject_standard_effects(p,ea.standard_effect_at,EFFECT_NON_FUNCTION);
      fe_attr_validate(p,ea.diagnostics,ATTR_ENUMERATOR);
      last = n.loc;
      Type *source = NULL;
      if (p_accept(p,"=")) {
        Expr *e = p_assignment(p);
        uint64_t lo, hi;
        if (!fe_is_integer(e->type)) {
          fe_semantic_error(n.loc,"enumerator is not an integer constant expression");
          value = (EnumNumber){0};
        } else {
          p_const_words(p,e,&lo,&hi);
          EnumWide bits = ((EnumWide)hi << 64) | lo;
          value.negative = !e->type->uns && (hi >> 63);
          value.mag = value.negative ? 0-bits : bits;
          source = enum_unqual(e->type);
        }
      } else if (previous) {
        if (value.negative) {
          if (--value.mag==0)value.negative = false;
        } else if (value.mag==~(EnumWide)0) {
          fe_semantic_error(n.loc,"overflow in enumeration values");
          value.mag = 0; /* parse following declarations, but do not emit */
        } else ++value.mag;
      }
      Enumerator *prev = old ? old->values : NULL;
      while (prev && strcmp(prev->var->name,n.text))prev = prev->next;
      Type *et = fixed ? t : prev ? prev->var->type : integer;
      bool outside_int = !enum_fits(value,32,false), range_error = false;
      if (fixed) {
        if (!enum_fits(value,fixed->bits,fixed->uns)) {
          fe_semantic_error(n.loc,source?"enumerator value outside the range of underlying type":
                            "overflow in enumeration values");
          range_error = true;
        }
      } else if (prev) {
        /* A redeclaration keeps the enumerator's established type. In
           particular, fitting the inferred enum representation does not
           suffice if the original enumerators all had type int. */
        if (!enum_fits(value,et->bits,et->uns)) {
          fe_semantic_error(n.loc,"value of redeclared enumerator outside the range of its previous type");
          range_error = true;
        }
      } else if (outside_int) {
        p_c11_compat(p,n.loc,"ISO C restricts enumerator values to range of 'int' before C23");
        if (!c23(p))enum_range_diagnostic(p,n.loc,"ISO C restricts enumerator values to range of 'int'");
        if (source)et = source;
        else if (previous&&enum_fits(value,previous->bits,previous->uns))et =
            previous;
        else {
          et = enum_widen(value,previous&&previous->uns);
          if (!et) {
            fe_semantic_error(n.loc,"overflow in enumeration values");
            et = previous;
          }
        }
        if (!enum_fits(value,64,source?!value.negative:et->uns)) {
          outside_standard = true;
          if (c23(p))enum_range_diagnostic(p,n.loc,"enumerator value outside the range of 'intmax_t' or 'uintmax_t'");
        }
      }
      previous = et;
      EnumWide bits = value.negative ? 0-value.mag : value.mag;
      uint64_t lo = (uint64_t)bits, hi = (uint64_t)(bits >> 64);
      if (old) {
        recovering_range |= range_error;
        if (!prev||(!range_error&&(prev->var->enum_value!=lo||prev->var->enum_value_hi!=hi))) {
          if (prev) {
            fe_semantic_error(n.loc,"conflicting redeclaration of enumerator '%s'",n.text);
            fe_note(prev->var->loc,"previous definition of '%s'",n.text);
          }
          if (!conflict_at.path)conflict_at = n.loc;
        }
      }
      Enumerator **slot = NULL;
      Enumerator *duplicate = enum_seen_find(&seen,ed->values,n,&slot);
      if (duplicate) {
        fe_semantic_error(n.loc,"redeclaration of enumerator '%s'",n.text);
        fe_note(duplicate->var->loc,"previous definition of '%s'",n.text);
        if (old&&!conflict_at.path)conflict_at = n.loc;
        continue;
      }
      Var *v = prev ? prev->var : fe_ast_alloc(sizeof *v);
      if (!prev) {
        *v = (Var){
          .kind = V_ENUM, .name = n.text, .loc = n.loc, .type = et,
          .enum_value = lo, .enum_value_hi = hi,
          .defined = true
        };
        if (c23(p))p_bind_enumerator(p,v);
        else p_bind(p,v);
      }
      if (ea.diagnostics)fe_attr_merge(&fe_var_rare_ensure(v)->attrs,ea.diagnostics);
      Enumerator *entry = fe_ast_alloc(sizeof *entry);
      *entry = (Enumerator){v, ed->values};
      ed->values = entry;
      if (slot)*slot = entry;
      ++seen.count;
      EnumNumber *extreme = value.negative ? &down : &up;
      if (value.mag>extreme->mag)*extreme = value;
    } while (p_accept(p,","));
    free(seen.slots);
    p_expect(p,"}");
    active_tags = active.outer;
    if (gnu_attribute(p))parse_attributes(p,&att,true,NULL,&att.diagnostics,ALIAS_TYPE);
    fe_attr_validate(p,att.diagnostics,ATTR_TAG_DEF);
    fe_attr_merge(&fe_type_tag_ensure(t)->attrs,att.diagnostics);
    if (old) {
      size_t nold = 0, nnew = 0;
      for (Enumerator *e=old->values;e;e=e->next)nold++;
      for (Enumerator *e=ed->values;e;e=e->next)nnew++;
      if (conflict_at.path||(nold!=nnew&&!recovering_range))
      fe_semantic_error(conflict_at.path?conflict_at:start.loc,"conflicting redefinition of enum '%s'",name);
    }
    if (att.packed)fe_attr_merge(&fe_type_tag_ensure(t)->attrs,&(FeAttrs){.loc=start.loc,.packed=true});
    if (!fixed&&!old) {
      bool uns = !down.negative;
      bool narrow = att.packed || (p->options && p->options->short_enums);
      if (narrow&&enum_fits(down,8,uns)&&enum_fits(up,8,uns))base = fe_integer(8,uns,1);
      else if (narrow&&enum_fits(down,16,uns)&&enum_fits(up,16,uns))base =
          fe_integer(16,uns,2);
      else if (enum_fits(down,32,uns)&&enum_fits(up,32,uns))base = fe_integer(32,uns,3);
      else if (enum_fits(down,64,uns)&&enum_fits(up,64,uns))base = fe_integer(64,uns,4);
      else {
        /* Pedantic C23 restricts enum values to intmax_t/uintmax_t. In
           GNU/non-pedantic mode native __int128 can cover mixed extremes. */
        if (!outside_standard&&c23(p))enum_range_diagnostic(p,last,"enumeration values exceed range of 'intmax_t'");
        if (!enum_fits(down,128,uns)||!enum_fits(up,128,uns)) {
          fe_warn(last,"enumeration values exceed range of largest integer");
          uns = true;
        }
        base = fe_integer(128,uns,6);
      }
      /* Completed nonfixed enumerators only keep plain int when every
         constant fits int; otherwise their type is the enum itself. */
      bool all_int = enum_fits(down,32,false) && enum_fits(up,32,false);
      for (Enumerator *e=ed->values;e;e=e->next)e->var->type = all_int
          ? integer : t;
    }
  }
  enum_layout(t,base);
  t->incomplete = !defining && !fixed && t->incomplete;
  if (!t->incomplete)complete_qualifiers(t);
  return t;
}
