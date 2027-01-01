/* Block-local register snapshots of ordinary full-width vector memory.
 * Distinct incoming pointers can alias: a store kills every conflicting or
 * unknown relation. Only an identical immutable pointer base with disjoint
 * byte intervals, or a separately proven closed local, survives the store. */
static bool vt_word(CirType t) {
  return (t.kind==CIR_INT||t.kind==CIR_PTR)&&!t.abi&&
         ((t.bits==t.size*8&&(t.bits==8||t.bits==16||t.bits==32||t.bits==64))||
          (t.size==1&&(t.flags&CIR_BOOL)&&t.bits==1))&&!(t.flags&~(CIR_UNSIGNED|CIR_BOOL));
}
static void vt_invalidate(VecMem *v,CirId id,uint64_t width) {
  VAddr key=v->key[id].address;
  unsigned out=0;
  for(unsigned j=0;key.root&&j<v->count;++j) {
    VEntry e=v->entries[j];bool keep=false;
    if(e.key.root==key.root)
      keep=(int64_t)e.key.off+32<=key.off||(int64_t)key.off+(int64_t)width<=e.key.off;
    else keep=v->key[e.key.root].closed||v->key[key.root].closed;
    if(keep)v->entries[out++]=e;
  }
  v->count=out;
}
static void vt_visit(Fn *s,const CirInst *i) {
  VecMem *v=s->vmem;
  if(!v)return;
  if(v->block!=s->cur){v->block=s->cur;v->count=0;}
  bool store=false;uint64_t width=0;
  switch(i->op) {
  case CIR_PARAM:case CIR_LOCAL:case CIR_CONST:case CIR_FCONST:
  case CIR_VECTOR_LANE:case CIR_VECTOR_SPLAT:case CIR_VECTOR_BLENDV:
    return;
  case CIR_SYMBOL:if(is_local_data(s->symbols,i->sym))return;break;
  case CIR_PTRADD:case CIR_ADD:case CIR_SUB:case CIR_AND:case CIR_OR:case CIR_XOR:
  case CIR_SHL:case CIR_SHR:case CIR_MUL:case CIR_NEG:case CIR_BNOT:
  case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:
    if(vt_word(i->type)&&(!i->a||vt_word(s->values[i->a].type))&&
       (!i->b||vt_word(s->values[i->b].type)))return;
    break;
  case CIR_CAST:
    if((vt_word(i->type)&&vt_word(s->values[i->a].type))||
       (i->type.kind==CIR_AGG&&i->type.size==32&&s->values[i->a].is_vec_val))return;
    break;
  case CIR_LOAD:if(vt_word(i->type))return;break;
  case CIR_VECTOR_MEM:
    if(i->id)return;
    store=true;width=i->hi;break;
  case CIR_STORE:
    if(vt_word(i->type)){store=true;width=i->type.size;}break;
  case CIR_COPY:
    if(i->type.kind==CIR_AGG&&i->type.size<=128&&i->type.size&&
       !(i->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK))){
      store=true;width=i->type.size;
    }
    break;
  default: break;
  }
  if(store&&s->values[i->a].vec_capture)return;
  if(!store)v->count=0;
  else vt_invalidate(v,i->a,width);
}
static unsigned vt_lookup(Fn *s,CirId id) {
  VecMem *v=s->vmem;
  if(!v||v->block!=s->cur)return UINT_MAX;
  VAddr key=v->key[id].address;if(!key.root)return UINT_MAX;
  for(unsigned j=v->count;j--;) {
    VEntry e=v->entries[j];if(e.key.root==key.root&&e.key.off==key.off&&
       s->f.nv-e.value<=128){return e.value;}
  }
  return UINT_MAX;
}
static void vt_record(Fn *s,CirId id,unsigned value) {
  VecMem *v=s->vmem;
  if(!v||v->block!=s->cur)return;
  VAddr key=v->key[id].address;if(!key.root)return;
  if(v->count==12){memmove(v->entries,v->entries+1,11*sizeof *v->entries);v->count=11;}
  v->entries[v->count++]=(VEntry){key,value};
}
/* The source can alias the destination. Take the snapshot first, then
   invalidate any entries introduced by that very read before publishing it. */
static void vt_after_store(Fn *s,CirId id,unsigned width,unsigned value) {
  vt_invalidate(s->vmem,id,width);
  if(width==32)vt_record(s,id,value);
}
static bool vt_vec32(CirType t) {
  return t.kind==CIR_AGG && t.size==32 && t.abi==CIR_ABI_AVX256 && !t.flags;
}
static void vt_hidden(VecMem *v,CirId id) {
  v->key[id].closed=v->key[id].cast=v->key[id].snapshot=0;v->key[id].used=1;
}
/* Reuse prepare's whole-function operand walk. A private vector object's
   first use must be a complete write, and all writes and value consumers
   must be in one block. A new write binds a new immutable AIR value; old
   uses keep their captured value. A representation cast is eligible only
   when every use also consumes the complete value, never its address. */
static void vt_note_use(Fn *s,const CirInst *i,unsigned block,bool byvalue) {
  VecMem *v=s->vmem;VKey *k=v->key+i->id;
  if(!k->used&&i->op==CIR_LOCAL&&block==1&&!(i->subop&(CIR_LOCAL_ADDR_TAKEN|CIR_LOCAL_SAN_SCOPE))&&
     i->imm&&i->imm<=32) {
    k->closed=1;k->local_size=(uint8_t)i->imm;k->ptr_only=i->imm==8;
    k->scalar_only=i->imm==1||i->imm==2||i->imm==4||i->imm==8;
    k->snapshot=byvalue&&i->imm==32&&i->hi==32;
  }
  if(!k->used&&byvalue&&i->op==CIR_CAST&&i->a&&vt_vec32(i->type)){
    const Value *src=s->values+i->a;
    k->cast=src->block==block&&src->is_vec_val&&src->vec_bytes==32&&
            cir_type_identical(i->type,src->type);
  }
  for(unsigned side=0;side<2;++side){
    CirId id=side?i->b:i->a;if(!id)continue;
    VKey *u=v->key+id;u->used=1;
    bool copy=i->op==CIR_COPY && vt_vec32(i->type);
    if(u->closed) {
      bool scalar=!side&&(i->op==CIR_LOAD||i->op==CIR_STORE)&&vt_word(i->type);
      if(i->type.size>u->local_size||(!copy&&!scalar))u->closed=0;
      if(!scalar||i->type.size!=u->local_size)u->scalar_only=0;
      if(!scalar||i->type.kind!=CIR_PTR||i->type.size!=8)u->ptr_only=0;
      if(scalar&&i->op==CIR_STORE)++u->stores;
    }
    bool whole=((i->op==CIR_VECTOR_LANE||i->op==CIR_VECTOR_BLENDV)&&vt_vec32(i->type))||
               (side&&(copy||(i->op==CIR_VECTOR_MEM&&!i->id&&i->hi==32)));
    if(u->cast)u->cast=whole&&s->values[id].block==block?2:0;
    if(u->snapshot) {
      if(copy&&!side) {
        if(id==i->b||(u->write_block&&u->write_block!=block))u->snapshot=0;
        else u->write_block=block;
      } else if(whole&&u->write_block==block)u->read=1;
      else u->snapshot=0;
    }
  }
  if(i->op==CIR_SELECT)vt_hidden(v,i->yes);
  for(size_t j=0;j<cir_nargs(i);++j)vt_hidden(v,cir_arg(i,j));
}
static void vt_finish(Fn *s){
  const CirFn *f=s->src;VecMem *v=s->vmem;
  /* Hidden direct result-buffer writes are not represented by an ordinary
     COPY. These addresses must never be classified as private storage. */
  vt_hidden(v,s->return_local);
  for(unsigned id=1;id<f->next_id;++id) {
    CirId dest=s->values[id].sret_dest;
    if(dest&&dest!=UINT_MAX)vt_hidden(v,dest);
  }
  for(unsigned id=1;id<f->next_id;++id) {
    VKey *k=v->key+id;Value *val=s->values+id;
    if(k->cast==2){val->is_vec_val=true;val->vec_bytes=32;}
    if(k->snapshot&&k->read&&k->write_block){
      val->vec_capture=true;val->vec_bytes=32;val->exported=val->fixed_frame=false;
    }
  }
  /* Resolve exact SSA pointer identities, not aliasing guesses about
     different function parameters. Closed pointer slots can be rebound. */
  for(size_t b=0;b<f->len;++b)for(size_t j=0;j<f->blocks[b].len;++j){
    const CirInst *i=&f->blocks[b].inst[j];VKey *a=v->key+i->a,*k=v->key+i->id;
    if(i->id&&i->type.kind==CIR_PTR&&vt_word(i->type))k->address=(VAddr){i->id,0};
    k->literal_word=i->op==CIR_CONST&&vt_word(i->type)&&i->type.kind==CIR_INT;
    if(k->literal_word&&i->type.bits==64&&(int64_t)i->imm>=INT32_MIN&&(int64_t)i->imm<=INT32_MAX)
      k->imm_known=true,k->imm=(int32_t)i->imm;
    if(i->op==CIR_CAST&&i->type.kind==CIR_PTR&&vt_word(i->type)&&
       s->values[i->a].type.kind==CIR_PTR&&a->address.root)k->address=a->address;
    if(i->op==CIR_PTRADD&&a->address.root&&v->key[i->b].imm_known){
      int64_t off=(int64_t)a->address.off+v->key[i->b].imm;
      if(off>=INT32_MIN&&off<=INT32_MAX)k->address=(VAddr){a->address.root,(int32_t)off};
    }
    if(i->op==CIR_STORE&&a->closed&&a->ptr_only){
      a->held=(VAddr){0};a->writer=0;
      if(i->type.kind==CIR_PTR&&vt_word(i->type)){a->held=v->key[i->b].address;a->writer=(unsigned)b+1;}
    }
    if(i->op==CIR_LOAD&&i->type.kind==CIR_PTR&&vt_word(i->type)&&a->closed&&a->ptr_only&&
       a->held.root&&(a->writer==b+1||(a->writer==1&&a->stores==1)))k->address=a->held;
  }
}
