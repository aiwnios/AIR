/* Included by the native CIR backend after get(), put(), mem_width().
 * All runtime operands have already been evaluated in CIR. In particular
 * asm("..." : "+r"(a[i++])) must neither increment i nor load a[i] twice.
 */
#include "asm_air.h"
typedef struct RawPhase {
  struct RawPhase *next;
  AirCAsmPlan plan;
  PlacementMark *mark;
} RawPhase;
static void place_raw(void *context,unsigned raw,size_t offset,AirRawAsm *result){
  Fn *s=context;
  for(RawPhase *p=s->raw_phases;p;p=p->next)if(p->mark->raw==raw){
    fe_asm_measure_at(&p->plan,offset,&result->bytes,&result->len);
    p->mark->len=result->len;
    p->mark->phase=(unsigned)(offset&(p->mark->alignment-1));
    return;
  }
}
static const char *raw_frame_symbol(Fn *s,unsigned serial,unsigned j,int64_t displacement){
  char name[64];snprintf(name,sizeof name,".Lair_c23_frame_%u_%u",serial,j);
  FrameAsmRef *r=fe_alloc(sizeof(*r));
  *r=(FrameAsmRef){s->frame_asm_refs,s->f.nasms,fe_copy(name,strlen(name)),displacement};
  s->frame_asm_refs=r;
  return r->symbol;
}
/* Typed native fragments retain the opaque raw-asm scheduling barrier.
   Only the AIR target emits the instructions. */
static void native_fragment(Fn *s,AirX64Fragment fragment){
  AirFunction *f=&s->f;unsigned idx=f->nasms++;
  f->asms=more(f->asms,&f->asmcap,idx+1,sizeof *f->asms);
  f->asms[idx]=(AirRawAsm){.x64_fragment=fragment};
  put(s,AIR_RAW_ASM,AIR_U64,0,0,(int)idx,0);
}
static unsigned lower_gnu_jump(Fn *s,const CirInst *i,unsigned buffer){
  CirType ptr=s->values[i->a].type;
  if(ptr.kind!=CIR_PTR||ptr.bits!=64||ptr.size!=8)
    fe_error(i->loc,"CIR: GNU non-local jump requires a native pointer");
  if(s->code_model==CIR_ABSOLUTE_KERNEL||s->f.x64_realign_rsp)
    fe_error(i->loc,"GNU non-local jumps require standard native x86-64 ELF stack layout");
  AirFunction *f=&s->f;bool save=i->op==CIR_GNU_SETJMP;
  bool pin=false;
  for(int n=0;n<f->npins;n++)pin|=f->pin_regs[n]==11;
  if(!pin)f->pin_regs[f->npins++]=11;
  put(s,AIR_PIN_SET,AIR_U64,buffer,0,11,0);
  native_fragment(s,save?AIR_X64_FRAGMENT_GNU_SETJMP:AIR_X64_FRAGMENT_GNU_LONGJMP);
  return save?put(s,AIR_PIN_GET,AIR_U64,0,0,11,0):0;
}
static unsigned lower_asm(Fn *s,const CirInst *i) {
  const CirAsm *a=i->asm_data;
  if(!a || a->nops>AIR_ASM_MAX_OPS)fe_error(s->at,"malformed CIR inline assembler");
  AirCAsmOperand ops[AIR_ASM_MAX_OPS]={0};unsigned addr[AIR_ASM_MAX_OPS]={0};
  AirFunction *f=&s->f;
  unsigned flags[AIR_ASM_MAX_OPS]={0},nflags=0,flag_offset=0;
  for(unsigned j=0;j<a->nops;j++)nflags+=fe_asm_flag_constraint(a->ops[j].constraint);
  unsigned flag_base=nflags?frame(s,nflags,1):0;
  for(unsigned j=0;j<a->nops;j++) {
    const CirAsmOperand *o=a->ops+j;
    if(o->symbol&&cir_symbol_visibility(s->module,o->symbol))
      (void)symbol(s->symbols,o->symbol,false); /* emit ELF visibility for typed asm references */
    const char *constraint=o->constraint;
    bool tied_aggregate=o->type.kind==CIR_AGG&&!o->output&&
      ((*constraint>='0'&&*constraint<='9')||*constraint=='[');
    bool vector_xmm=!f->x64_no_sse&&
      (o->output?(!strcmp(constraint,"=x")||!strcmp(constraint,"+x")):!strcmp(constraint,"x"))&&
      ((o->type.kind==CIR_AGG&&air_x64_vec_abi_bytes(o->type.abi)==o->type.size&&
        (o->type.size==16||(o->type.size==32&&f->use_avx)||
         (o->type.size==64&&(f->target_features&AIR_FEATURE_AVX512F)))&&
        !(o->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK)))||
       (o->type.kind==CIR_FLOAT&&(o->type.bits==32||o->type.bits==64)));
    unsigned bits=o->type.kind==CIR_AGG?vector_xmm?o->type.size*8:0:o->type.bits;
    if(tied_aggregate)bits=8*mem_width(s,o->type);
    ops[j]=(AirCAsmOperand){.name=o->name,.constraint=o->constraint,.bits=bits,
      .fixed_register=o->fixed_register,.object=o->address,.stack_pointer=o->stack_pointer,
      .symbol=o->symbol,.addend=o->addend,
      .output=o->output,.addressable=!!o->address,.integer_const=o->integer_const,
      .is_unsigned=!!(o->type.flags&CIR_UNSIGNED),.imm=o->imm,
      .integer_type=o->type.kind==CIR_INT,.vector_xmm=vector_xmm};
    unsigned home=o->address?s->values[o->address].av:0;
    if(fe_asm_flag_constraint(constraint)){
      /* One byte per result, even when the C destination is a wider
         integer. The raw statement writes the byte through this frame alias;
         a separate unsigned load and typed store fill the whole result. */
      int64_t disp=(int64_t)f->v[flag_base].imm+flag_offset++;
      flags[j]=put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,(uint64_t)disp);
      ops[j].frame_symbol=raw_frame_symbol(s,a->serial,j,disp);
      if(o->address)addr[j]=get(s,o->address);
    }else if(home&&o->output&&!strcmp(o->constraint,"=m")&&!o->fixed_register&&
       o->type.bits&&o->type.size<=8&&(o->type.kind==CIR_INT||o->type.kind==CIR_PTR)&&
       f->v[home].op==AIR_FRAME_ADDR){
      /* The fixed home exists for the whole function. The extended asm
         must not require a GPR setup on a branch into its entry fragment. */
      ops[j].frame_symbol=raw_frame_symbol(s,a->serial,j,(int64_t)f->v[home].imm);
    }else if(o->address)addr[j]=get(s,o->address);
  }
  const char *active=s->src->section;
  if(!active && s->src->retain){
    size_t n=strlen(s->src->name)+7;char *name=fe_alloc(n);
    snprintf(name,n,".text.%s",s->src->name);active=name;
  }
  const PlacementFragment *placed=find_placement(s->placement,a);
  const char *pattern=placed?placed->text:a->text;
  const char *measure_pattern=placed&&placed->measurement?placed->measurement:pattern;
  AirCAsmPlan p=fe_asm_plan(s->at,measure_pattern,a->extended,ops,(unsigned)a->nops,
    &a->clobbers,&a->label_spellings,a->serial,active,s->code_model!=CIR_PIC,false);
  if(placed&&placed->measurement){
    AirCAsmPlan final=fe_asm_plan(s->at,pattern,a->extended,ops,(unsigned)a->nops,
      &a->clobbers,&a->label_spellings,a->serial,active,s->code_model!=CIR_PIC,true);
    if(final.pin_mask!=p.pin_mask||final.successor_pin!=p.successor_pin||
       final.has_side_section!=p.has_side_section||final.code_alignment!=p.code_alignment)
      fe_error(s->at,"inline asm placement changed its native operand binding");
    p.text=final.text;
    p.cfi_text=final.cfi_text;
  }
  /* Native IAS measures every authored code span with fixed-width
     branches, not just alignment-sensitive spans. Mark and independently
     prove each emitted raw span so final IAS cannot shorten one and silently
     invalidate AIR's already encoded control-flow displacements. The explicit
     legacy external assembler keeps its original proof subset. */
  const char *asm_mode=getenv("AIRCC_INTERNAL_AS");
  bool native_asm=!asm_mode||strcmp(asm_mode,"0");
  if(p.measurement||nflags||(placed&&placed->measurement)||
     (native_asm&&(p.length||p.has_side_section||p.has_symbol_directive||placed))){
    PlacementMark *mark=fe_alloc(sizeof(*mark));
    *mark=(PlacementMark){.next=s->placement_marks,.raw=f->nasms,.serial=a->serial,
      .len=(unsigned)p.length,.loc=s->at,.alignment=p.code_alignment};
    s->placement_marks=mark;
    if(p.measurement){
      /* Published function starts are multiples of the largest alignment.
         Therefore offset mod this alignment is the actual GAS phase. */
      unsigned exp=0;
      for(unsigned x=p.code_alignment;x>1;x>>=1)exp++;
      if(exp>s->fn_align)s->fn_align=exp;
      RawPhase *pending=fe_alloc(sizeof(*pending));
      *pending=(RawPhase){s->raw_phases,p,mark};s->raw_phases=pending;
      f->x64_place_raw=place_raw;f->x64_place_raw_context=s;
    }
  }
  if(s->f.x64_cfi){
    /* Opaque inline stack/frame effects cannot inherit the compiler's
       unwind state. Conservatively reject explicit stack/frame register
       use or instructions with implicit non-call stack adjustment. */
    size_t pop_at=p.length==3&&p.bytes[1]==0x41?2:1;
    bool saveflags=!p.has_side_section&&p.length==pop_at+1&&p.bytes[0]==0x9c&&
      (p.bytes[pop_at]&0xf8)==0x58&&(pop_at==2||(p.bytes[pop_at]&7)<4||
       (p.bytes[pop_at]&7)>5);
    const char *authored=p.cfi_text?p.cfi_text:p.text;
    char *lower=fe_copy(authored,strlen(authored));
    for(char *q=lower;*q;q++)if(*q>='A'&&*q<='Z')*q=(char)(*q-'A'+'a');
    static const char *const unsupported[]={
      "%rsp","%esp","%sp","%spl","%rbp","%ebp","%bp","%bpl",
      "push","pop","leave","enter","iret","lret","ret","xbegin","pusha","popa"
    };
    if(fe_asm_cfi_opaque_data(lower))fe_error(s->at,"cannot describe inline asm data in unwind tables");
    for(size_t j=0;!saveflags&&j<sizeof unsupported/sizeof *unsupported;j++){
      const char *word=unsupported[j],*q=lower;
      size_t n=strlen(word);
      while((q=strstr(q,word))){
        bool name_before=q!=lower&&((q[-1]>='a'&&q[-1]<='z')||q[-1]=='.'||q[-1]=='_');
        bool name_after=(q[n]>='a'&&q[n]<='z')||q[n]=='_';
        if(!name_before&&(!name_after||(strchr("bwlq",q[n])&&q[n]&&
           !(q[n+1]>='a'&&q[n+1]<='z'))))
          fe_error(s->at,"cannot describe inline asm '%s' stack effects in unwind tables",word);
        q+=n;
      }
    }
  }
  if(f->x64_gnu_setjmp&&(p.pin_mask&((1u<<3)|(15u<<12))))
    fe_error(s->at,"GNU __builtin_setjmp cannot preserve inline asm callee-saved register state");
  for(unsigned r=0;r<16;r++) if(p.pin_mask&(1u<<r)) {
    bool found=false;for(int k=0;k<f->npins;k++)if((unsigned)f->pin_regs[k]==r)found=true;
    if(!found)f->pin_regs[f->npins++]=(int)r;
  }
  /* Source SSA uses must be captured before the first physical assignment.
   * Otherwise the initial physical home for one input can be lost when a
   * preceding input writes an overlapping argument register. */
  unsigned inputs[AIR_ASM_MAX_OPS]={0};
  for(unsigned j=0;j<a->nops;j++) {
    const AirCAsmBinding *b=p.operands+j;const CirAsmOperand *o=a->ops+j;
    if(!b->load_input)continue;
    if(b->loc==ASM_MEMORY)inputs[j]=addr[j];
    else if(b->loc==ASM_XMM_VECTOR)inputs[j]=o->address?addr[j]:get(s,o->value);
    else if(o->value){
      inputs[j]=get(s,o->value);
      /* An aggregate value in CIR denotes its storage. A matching GNU
         register input carries its object bits, not a pointer to them. */
      if(o->type.kind==CIR_AGG&&b->loc==ASM_REGISTER)
        inputs[j]=put(s,AIR_LOAD,AIR_U64,inputs[j],0,(int)mem_width(s,o->type),0);
    }
    else if(o->address)inputs[j]=put(s,AIR_LOAD,AIR_U64,addr[j],0,(int)mem_width(s,o->type),0);
    else if(o->integer_const)inputs[j]=rawimm(s,o->imm);
    else fe_error(s->at,"asm register operand lacks a CIR value");
    if(o->type.kind==CIR_FLOAT && (b->loc==ASM_REGISTER||b->loc==ASM_XMM_VECTOR) && o->value)
      inputs[j]=put(s,AIR_BITCAST_F2I,AIR_U64,inputs[j],0,0,0);
  }
  for(unsigned j=0;j<a->nops;j++)if(p.operands[j].load_input)
    put(s,AIR_PIN_SET,AIR_U64,inputs[j],0,p.operands[j].pin,0);
  unsigned idx=f->nasms;
  f->asms=more(f->asms,&f->asmcap,idx+1,sizeof *f->asms);
  s->raw_text=more(s->raw_text,&s->raw_cap,idx+1,sizeof *s->raw_text);
  /* Record authored memory/cc effects before attempting a checked register
     contract, so an explicit barrier survives even when the bytes use less. */
  unsigned asm_memory=0;
  if(p.memory_clobber)asm_memory|=AIR_ASM_MEMORY_READ|AIR_ASM_MEMORY_WRITE;
  for(unsigned j=0;j<a->nops;j++){
    if(p.operands[j].loc!=ASM_MEMORY&&p.operands[j].loc!=ASM_FRAME_MEMORY)continue;
    if(a->ops[j].output)asm_memory|=AIR_ASM_MEMORY_WRITE;
    const char *constraint=a->ops[j].constraint;
    if(*constraint=='&')constraint++;
    if(!a->ops[j].output||*constraint=='+')asm_memory|=AIR_ASM_MEMORY_READ;
  }
  f->asms[idx]=(AirRawAsm){.bytes=p.bytes,.len=(unsigned)p.length,.reloc_start=idx,
    .nrelocs=(p.length||p.has_side_section||p.has_symbol_directive||placed||p.measurement)?1u:0u,
    .memory=(uint8_t)asm_memory,.flags_written=(uint8_t)(p.flags_clobber?0xff:0)};
  const char *contract_mode=getenv("AIR_C23_ASM_CONTRACT");
  if(native_asm&&a->extended&&!a->is_volatile&&!a->labels.len&&
     !a->label_spellings.len&&!placed&&contract_mode&&!strcmp(contract_mode,"1"))
    (void)fe_asm_publish_contract(&p,ops,&a->clobbers,&f->asms[idx]);
  if(getenv("AIR_C23_ASM_CONTRACT_TRACE")){
    const AirRawAsm *r=&f->asms[idx];
    fprintf(stderr,"C23_ASM_CONTRACT %s serial=%u checked=%u gpr_only=%u mem=%u "
      "inputs=%04x outputs=%04x clobbers=%04x pinned=%04x flags=%02x\n",
      s->src->name,a->serial,!!r->contract,!!air_raw_asm_gpr_only(r),r->memory,
      r->gpr_inputs,r->gpr_outputs,r->gpr_clobbers,r->gpr_pinned,r->flags_written);
  }
  f->nasms++;s->raw_text[idx]=p.text;
  put(s,AIR_RAW_ASM,AIR_U64,0,0,(int)idx,0);
  for(unsigned j=0;j<a->nops;j++)if(p.operands[j].read_output||flags[j]) {
    unsigned v=flags[j]?put(s,AIR_LOAD,AIR_U64,flags[j],0,1,0):
      put(s,AIR_PIN_GET,AIR_U64,0,0,p.operands[j].pin,0);
    put(s,AIR_STORE,AIR_U64,addr[j],v,(int)mem_width(s,a->ops[j].type),0);
  }
  return p.successor_pin<0?0:put(s,AIR_PIN_GET,AIR_U64,0,0,p.successor_pin,0);
}
static size_t emit_raw_text(FILE *out,Fn *s,const AirReloc *rel,const uint8_t *bytes,size_t size) {
  AirReloc r=*rel;
  if(r.kind!=AIR_RELOC_RAW||r.id>=s->f.nasms||r.count!=1)fe_error(s->at,"invalid inline assembler relocation ID");
  const AirRawAsm *a=&s->f.asms[r.id];
  /* Side-section-only templates can have no primary bytes to compare. */
  if(r.site>size||a->len>size-r.site||(a->len&&memcmp(bytes+r.site,a->bytes,a->len)))
    fe_error(s->at,"inline assembler relocation differs from AIR machine bytes");
  PlacementMark *mark=s->placement_marks;
  while(mark&&mark->raw!=r.id)mark=mark->next;
  if(mark)fprintf(out,".Lair_c23_asm_span_%u_b:\n",mark->serial);
  fputs("\t#APP\n",out);
  const char *asm_mode=getenv("AIRCC_INTERNAL_AS");
  if(!asm_mode||strcmp(asm_mode,"0"))fe_asm_write_native_text(out,s->raw_text[r.id]);
  else fputs(s->raw_text[r.id],out);
  fputs("\n\t#NO_APP\n",out);
  if(mark){
    fprintf(out,".Lair_c23_asm_span_%u_e:\n",mark->serial);
    PlacementMark *emitted=fe_alloc(sizeof(*emitted));*emitted=*mark;
    emitted->next=*s->asm_proof;*s->asm_proof=emitted;
  }
  for(FrameAsmRef *ref=s->frame_asm_refs;ref;ref=ref->next)if(ref->raw_index==r.id){
    int64_t disp=ref->offset+s->f.x64_frame_base_disp;
    if(disp<INT32_MIN||disp>INT32_MAX)fe_error(s->at,"asm frame displacement out of range");
    fprintf(out,"\t.set %s,%lld\n",ref->symbol,(long long)disp);
  }
  return a->len;
}
