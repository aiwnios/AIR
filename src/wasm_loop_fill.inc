/* A pre-tested, scalar countdown with a loop-invariant integer store:
 *
 *   while (n != 0) { *p = value; p += width; --n; }
 *
 * Strip-mine its full chunks before the original header (the tail and
 * the complete slow path stay unchanged). Block-local AIR values cannot
 * escape. Only p and n change in this loop. This is intentionally restricted
 * to non-shared standalone memory64: replacing independent stores changes
 * what other threads can observe. Do not elide poll/exception boundaries.
 */
static int fill_word(AirType t) { return t==AIR_U64 || t==AIR_I64; }

static int fill_step(const AirFunction *f,unsigned id,unsigned slot,uint64_t step) {
  const AirValue *v=&f->v[id];
  if (!fill_word(v->type) || (v->op!=AIR_ADD && v->op!=AIR_SUB)) return 0;
  const AirValue *a=&f->v[v->a], *b=&f->v[v->b];
  if (v->op==AIR_ADD && a->op==AIR_IMM) { const AirValue *tmp=a; a=b; b=tmp; }
  return a->op==AIR_VGET && a->imm==slot && b->op==AIR_IMM &&
    (v->op==AIR_ADD ? b->imm : UINT64_C(0)-b->imm)==step;
}

static void wasm_try_vector_fill(Wasm *w,const AirFunction *f,const AirAllocation *alloc,
                                 unsigned k,unsigned nargs) {
  const AirBlock *h=&f->block[k];
  if (h->exit!=AIR_JNZ || k+2>=f->nb || h->target!=k+2 || air_jnz_false(h,k)!=k+1 || h->end-h->start>8) return;
  const AirBlock *b=h+1;
  if (b->exit!=AIR_JMP || b->target!=k || b->end-b->start>32) return;
  const AirValue *cond=&f->v[h->result];
  const AirValue *nval;
  if (cond->op==AIR_ZERO) nval=&f->v[cond->a];
  else if (cond->op==AIR_ICMP) {
    nval=&f->v[cond->a];
    const AirValue *zero=&f->v[cond->b];
    if (cond->aux==AIR_CC_EQ && nval->op==AIR_IMM) {
      const AirValue *tmp=nval; nval=zero; zero=tmp;
    }
    if ((cond->aux!=AIR_CC_EQ && cond->aux!=AIR_CC_SLE && cond->aux!=AIR_CC_ULE) ||
        zero->op!=AIR_IMM || zero->imm!=0) return;
  } else return;
  if (nval->op!=AIR_VGET || !fill_word(nval->type) || !fill_word(f->vars[nval->imm].type)) return;
  unsigned nslot=(unsigned)nval->imm, pslot=UINT_MAX, width=0;
  const AirValue *pattern=NULL;
  for (unsigned i=h->start;i<h->end;i++) if (alloc->last[i]) {
    AirOp op=f->v[i].op;
    if (op!=AIR_IMM && op!=AIR_VGET && op!=AIR_ZERO && op!=AIR_ICMP) return;
  }
  int moved_p=0,moved_n=0;
  for (unsigned i=b->start;i<b->end;i++) if (alloc->last[i]) {
    const AirValue *v=&f->v[i];
    switch (v->op) {
    case AIR_IMM: case AIR_ARG: case AIR_ADD: case AIR_SUB: break;
    case AIR_VGET:
      if ((moved_p && v->imm==pslot) || (moved_n && v->imm==nslot)) return;
      break;
    case AIR_STORE: {
      if (width || (v->aux!=1 && v->aux!=2 && v->aux!=4 && v->aux!=8)) return;
      const AirValue *ptr=&f->v[v->a]; pattern=&f->v[v->b];
      if (ptr->op!=AIR_VGET || !fill_word(ptr->type) || !fill_word(f->vars[ptr->imm].type)) return;
      pslot=(unsigned)ptr->imm; width=(unsigned)v->aux;
      if (pslot==nslot || !air_int_width(pattern->type)) return;
      if (pattern->op!=AIR_ARG && pattern->op!=AIR_IMM &&
          !(pattern->op==AIR_VGET && pattern->imm!=pslot && pattern->imm!=nslot)) return;
      break;
    }
    case AIR_VSET:
      if (!width) return; /* Keep pointer pre- vs post-increments unambiguous. */
      if (v->imm==pslot && !moved_p && fill_step(f,v->a,pslot,width)) moved_p=1;
      else if (v->imm==nslot && !moved_n && fill_step(f,v->a,nslot,UINT64_MAX)) moved_n=1;
      else return;
      break;
    default: return; /* Includes other effects, atomic accesses, loads, and calls. */
    }
  }
  if (!moved_p || !moved_n) return;
  if (pattern->op == AIR_ARG && (uint64_t)pattern->imm >= nargs) return;

  unsigned p=nargs+pslot,n=nargs+nslot,lg=width==8?3:width==4?2:width==2?1:0;
  unsigned lanes=16/width;
  int signed_count=cond->op==AIR_ICMP && cond->aux==AIR_CC_SLE;
  local(w,0x20,n); iconst(w,0x42,lanes); put(w,signed_count?0x59:0x5a); /* n >= lanes */
  put(w,0x04); put(w,0x40);
  /* Prove the whole span fits BEFORE widening any store. On OOB, enter the
   * original loop so its valid scalar prefix remains visible after the trap.
   * Subtraction and a shift avoid overflow from n*width and p+n*width. */
  local(w,0x20,p); put(w,0x3f); put(w,0); iconst(w,0x42,16); put(w,0x86); put(w,0x58);
  local(w,0x20,n); put(w,0x3f); put(w,0); iconst(w,0x42,16); put(w,0x86);
  local(w,0x20,p); put(w,0x7d);
  if (lg) { iconst(w,0x42,lg); put(w,0x88); }
  put(w,0x58); put(w,0x71); /* p <= limit && n <= ((limit-p) >> lg) */
  put(w,0x04); put(w,0x40);
  if (width!=1) { put(w,0x03); put(w,0x40); }
  local(w,0x20,p);
  if (pattern->op==AIR_IMM) iconst(w,0x42,pattern->imm);
  else local(w,0x20,(unsigned)pattern->imm+(pattern->op==AIR_VGET?nargs:0));
  if (width!=8) put(w,0xa7); /* i32.wrap_i64 */
  if (width==1) {
    /* Bulk fill can clear the entire proven range in one instruction, including the tail. */
    local(w,0x20,n); put(w,0xfc); put(w,11); put(w,0); /* memory.fill */
    local(w,0x20,p); local(w,0x20,n); put(w,0x7c); local(w,0x21,p);
    iconst(w,0x42,0); local(w,0x21,n);
    put(w,0x0b); put(w,0x0b);
    return;
  }
  put(w,0xfd); put(w,15+lg); /* i16x8/i32x4/i64x2.splat */
  put(w,0xfd); put(w,11); put(w,0); put(w,0); /* unaligned v128.store */
  local(w,0x20,p); iconst(w,0x42,16); put(w,0x7c); local(w,0x21,p);
  local(w,0x20,n); iconst(w,0x42,lanes); put(w,0x7d); local(w,0x22,n);
  iconst(w,0x42,lanes); put(w,0x5a); local(w,0x0d,0);
  put(w,0x0b); put(w,0x0b); put(w,0x0b);
}
