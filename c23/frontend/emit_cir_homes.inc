/* A private frame contains its parent link followed by addresses, not
   copies, of the enclosing automatic objects a nested body can use. */
static CV cframe_for(CL *c,const Var *owner,SrcLoc at) {
  if (owner==c->fn&&c->frame)return c->frame;
  CV frame = c->parent_frame;
  for (const Var *f=fe_var_lexical_owner(c->fn);f&&frame;f=fe_var_lexical_owner(f)) {
    if (f==owner)return frame;
    frame = cload(c,c->ptr,frame,at);
  }
  fe_error(at,"nested function's enclosing frame is not active");
}
static CV cframe_slot(CL *c,CV frame,unsigned slot,SrcLoc at) {
  return cptroff(c,frame,cint(c,c->u64,(uint64_t)slot*c->ptr->size,at),at);
}
/* The authoritative stack retains binding lifetime and scope order, while
   the large-context index stores contiguous pointer-key/entry pairs.
   Compare uintptr_t keys (not relational comparisons on unrelated C
   pointers), and check exact Var identity when returning a binding.
   Equal keys are newest-first. The pending suffix is oldest-first and
   receives appended bindings without sorting until a lookup needs them. */
enum { C_HOME_VECTOR_THRESHOLD = 64, C_HOME_SMALL_BATCH = 8 };
static size_t chome_lower_bound(const CHomeEntry *entries,size_t n,uintptr_t key) {
  size_t lo = 0, hi = n;
  while (lo<hi) {
    size_t i = lo+(hi-lo) / 2;
    if (entries[i].key<key)lo = i+1;
    else hi = i;
  }
  return lo;
}
static void chome_reserve(CL *c,size_t n) {
  if (n<=c->home_capacity)return;
  size_t cap = c->home_capacity ? c->home_capacity : C_HOME_VECTOR_THRESHOLD*2;
  while (cap<n) {
    if (cap>SIZE_MAX/2/sizeof(CHomeEntry))
    fe_error(c->fn->loc,"too many C IR home bindings");
    cap *= 2;
  }
  CHomeEntry *p = realloc(c->home_entries,cap*sizeof(*p));
  if (!p)fe_error(c->fn->loc,"out of memory");
  c->home_entries = p;
  c->home_capacity = cap;
}
static void chome_activate(CL *c) {
  chome_reserve(c,c->home_count);
  size_t i = 0;
  /* AIR_SORT is stable: gather newest-to-oldest so equal keys preserve
     lexical binding precedence, including inline shadow bindings. */
  for (CHome *h=c->homes;h;h=h->next)
  c->home_entries[i++] = (CHomeEntry){(uintptr_t)h->var, h};
  chome_sort(c->home_entries,c->home_count);
  c->home_sorted = c->home_count;
}
static void chome_append(CL *c,CHome *h) {
  ++c->home_count;
  if (!c->home_entries)return;
  chome_reserve(c,c->home_count);
  c->home_entries[c->home_count-1] = (CHomeEntry){(uintptr_t)h->var, h};
}
static void chome_flush(CL *c) {
  size_t prefix = c->home_sorted, n = c->home_count;
  if (prefix==n)return;
  CHomeEntry *entries = c->home_entries;
  size_t tail = n-prefix;
  if (tail<=C_HOME_SMALL_BATCH) {
    /* Incremental insertion of oldest-to-newest entries puts each new
       binding before any earlier equal key and leaves the pending suffix
       unchanged beyond the inserted entry. */
    for (size_t i=prefix;i<n;i++) {
      CHomeEntry entry = entries[i];
      size_t at = chome_lower_bound(entries,i,entry.key);
      memmove(entries+at+1,entries+at,(i-at)*sizeof(*entries));
      entries[at] = entry;
    }
  } else {
    /* Sort only the append batch (newest-first for equal keys). Merge
       backward into the full vector, using scratch for the short suffix.
       On ties take the old prefix first at the back, preserving newest
       binding at the front. Prefix entries left over need not move. */
    for (size_t i=prefix,j=n-1;i<j;++i,--j) {
      CHomeEntry tmp = entries[i];
      entries[i] = entries[j];
      entries[j] = tmp;
    }
    chome_sort(entries+prefix,tail);
    CHomeEntry small[64];
    CHomeEntry *scratch = tail <= 64 ? small : malloc(tail*sizeof(*scratch));
    if (!scratch)fe_error(c->fn->loc,"out of memory");
    memcpy(scratch,entries+prefix,tail*sizeof(*scratch));
    size_t i = prefix, j = tail, k = n;
    while (j) {
      if (i&&entries[i-1].key>=scratch[j-1].key)entries[--k] = entries[--i];
      else entries[--k] = scratch[--j];
    }
    if (scratch!=small)free(scratch);
  }
  c->home_sorted = n;
}
static void chome_restore(CL *c,CHome *outer,size_t outer_count) {
  if (c->home_entries) {
    size_t n = c->home_count;
    for (CHome *h=c->homes;h!=outer;h=h->next) {
      if (n>c->home_sorted) {
        /* Unsearched new entries are still in insertion order. */
        if (c->home_entries[n-1].home!=h)
        fe_error(c->fn->loc,"internal: C IR home append scope mismatch");
        --n;
        continue;
      }
      size_t at = chome_lower_bound(c->home_entries,n,(uintptr_t)h->var);
      if (at==n||c->home_entries[at].home!=h)
      fe_error(c->fn->loc,"internal: C IR home vector scope mismatch");
      memmove(c->home_entries+at,c->home_entries+at+1,(n-at-1)*sizeof(*c->home_entries));
      --n;
      --c->home_sorted;
    }
  }
  c->homes = outer;
  c->home_count = outer_count;
}
static CHome *cfind_home(CL *c,const Var *v) {
  if (!c->home_entries&&c->home_count>=C_HOME_VECTOR_THRESHOLD)
  chome_activate(c);
  if (c->home_entries) {
    chome_flush(c);
    size_t at = chome_lower_bound(c->home_entries,c->home_count,(uintptr_t)v);
    if (at<c->home_count&&c->home_entries[at].home->var==v)
    return c->home_entries[at].home;
    return NULL;
  }
  for (CHome *h=c->homes;h;h=h->next)if (h->var==v)return h;
  return NULL;
}
/* A NULL lookup result is meaningful: captured locals may live in a parent
   frame. Never retain this binding across a change to the inline scope. */
static CV chome_resolved(CL *c,const Var *v,const CHome *h) {
  if (v->kind==V_GLOBAL_RSP)fe_error(v->loc,"reserved stack register has no object address");
  if (v->kind==V_FUNCTION&&fe_var_lexical_owner(v))
  fe_error(v->loc,"nested function '%s' can only be called directly",v->name);
  if (v->local) {
    if (h) {
      if (h->value_only)fe_error(v->loc,"internal: address requested for inline value");
      return h->ptr;
    }
    unsigned cslot = fe_var_capture_slot(v);
    if (cslot&&v->lexical_owner&&v->lexical_owner!=c->fn) {
      CV frame = cframe_for(c,v->lexical_owner,v->loc);
      return cload(c,c->ptr,cframe_slot(c,frame,cslot,v->loc),v->loc);
    }
    fe_error(v->loc,"use of undeclared C IR local '%s'",v->name?v->name:"<unnamed>");
  }
  const FeAttrs *attrs = fe_var_attrs(v);
  uint8_t sym_subop = 0;
  if (v->tls) {
    bool vis_local = attrs && (attrs->visibility == FE_VIS_HIDDEN
        || attrs->visibility == FE_VIS_INTERNAL);
    bool is_weak = attrs && attrs->weak;
    bool custom_sec = attrs && attrs->section;
    if (!is_weak&&!custom_sec&&(v->internal||v->defined||!v->external||vis_local))
    sym_subop = CIR_TLS_LOCAL_DEF;
  } else if (v->kind==V_FUNCTION&&v->type&&v->type->kind==TY_FN&&
           !v->type->vararg&&!v->type->ms_abi&&!v->type->preserve_none&&
           !(attrs&&(attrs->weak||attrs->returns_twice))) {
    sym_subop = CIR_SYM_FUNC;
  }
  return ci(c,(CirInst){.op=v->tls?CIR_TLS_ADDR:CIR_SYMBOL,.type=cir_type(c->ptr),
                      .subop=sym_subop,.sym=linkname(v),.loc=v->loc});
}
static CV chome(CL *c,const Var *v) {
  return chome_resolved(c,v,v->local?cfind_home(c,v):NULL);
}
static CHome *chome_alloc(CL *c) {
  if (c->home_inline_used<C_HOME_INLINE)return &c->home_inline[c->home_inline_used++];
  if (!c->home_blocks||c->home_used==C_HOME_BLOCK) {
    CHomeBlock *block = malloc(sizeof *block);
    if (!block)fe_error(c->fn->loc,"out of memory");
    block->next = c->home_blocks;
    c->home_blocks = block;
    c->home_used = 0;
  }
  return &c->home_blocks->nodes[c->home_used++];
}
static void chome_dispose(CL *c) {
  /* The authoritative binding stack and optional sorted index are private
     to this one lowering context. CIR stores the resolved IDs, not homes. */
  while (c->home_blocks) {
    CHomeBlock *next = c->home_blocks->next;
    free(c->home_blocks);
    c->home_blocks = next;
  }
}
static void cbind_at(CL *c,Var *v,CV ptr) {
  CHome *h = chome_alloc(c);
  *h = (CHome){.var = v, .ptr = ptr, .next = c->homes};
  c->homes = h;
  chome_append(c,h);
}
static void cbind_value(CL *c,Var *v,CV value) {
  cbind_at(c,v,0);
  c->homes->value_only = true;
  c->homes->value = value;
}
static void cbind(CL *c,Var *v) {
  CV ptr = ctmp(c,v->type,v->loc);
  cbind_at(c,v,ptr);
  if (!c->inline_active&&!c->fn_escape_barrier&&c->f&&c->f->len>0) {
    /* Stamp declaration-level escape/scalar classification directly onto
     * CIR_LOCAL.subop so SROA, scoped_mem2reg, and AIR AA inherit it once.
     * Only pure non-aggregate scalars (ints, ptrs, floats) can safely carry
     * CIR_LOCAL_NO_ESCAPE: arrays decay implicitly and structs/unions can
     * escape without X_ADDR via array-member decay, CIR_BY_MEMORY call args,
     * sret slots, or CIR_COPY. */
    uint8_t flags = 0;
    bool special = v->rare && (v->rare->capture_slot || v->rare->register_name
        ||
        v->rare->cleanup_fn || (v->rare->attrs && v->rare->attrs->has_cleanup));
    if (v->cir_addr_taken||special) {
      flags = CIR_LOCAL_ADDR_TAKEN;
    } else if (v->type&&(cdirect_scalar_type(v->type)||
             (v->type->kind==TY_FLOAT&&!v->type->is_volatile&&!v->type->is_atomic))) {
      flags = CIR_LOCAL_NO_ESCAPE;
      if (cdirect_scalar_type(v->type)&&!v->type->is_volatile&&!v->type->is_atomic)
      flags |= CIR_LOCAL_SCALAR;
      if (!v->cir_mutated_or_addr)flags |= CIR_LOCAL_SINGLE_DEF;
    }
    CirBlock *eb = &c->f->blocks[0];
    for (size_t k=eb->len;k-->0;) {
      if (eb->inst[k].id==ptr&&eb->inst[k].op==CIR_LOCAL) {
        eb->inst[k].subop |= flags;
        if (special)eb->inst[k].subop &= ~CIR_LOCAL_PLAIN_WORD_RECORD;
        break;
      }
    }
  }
  if (c->inline_active&&c->inline_active->callback_origin&&c->m->inline_residency) {
    CirFn *f = c->f;
    if (f->ninline_homes==f->inline_home_cap) {
      /* Inline node budgets bound this source-only list. Arena ownership
         matches the other transient frontend definition metadata. */
      size_t cap = f->inline_home_cap ? 2*f->inline_home_cap : 8;
      if (cap>2048)return; /* optional provenance never changes lowering */
      CirId *ids = fe_alloc(cap*sizeof *ids);
      if (f->ninline_homes)memcpy(ids,f->inline_homes,f->ninline_homes*sizeof *ids);
      f->inline_homes = ids;
      f->inline_home_cap = cap;
    }
    f->inline_homes[f->ninline_homes++] = ptr;
  }
}
static void cbuild_frame(CL *c,const Type *ft) {
  if (!c->fn->has_nested)return;
  SrcLoc at = c->fn->loc;
  c->frame = ci(c,(CirInst){.op=CIR_LOCAL,.type=cir_type(c->ptr),
    .imm=((uint64_t)fe_var_capture_count(c->fn)+1)*c->ptr->size,.hi=c->ptr->align,.loc=at});
  CV parent = c->parent_frame ? c->parent_frame : cint(c,c->ptr,0,at);
  cstore(c,c->ptr,c->frame,parent,at);
  const Var *lists[] = {ft->params, c->fn->locals};
  for (unsigned i=0;i<2;i++)for (const Var *v=lists[i];v;v=v->next) {
    unsigned cslot = fe_var_capture_slot(v);
    if (cslot)
    cstore(c,c->ptr,cframe_slot(c,c->frame,cslot,at),chome(c,v),at);
  }
}
