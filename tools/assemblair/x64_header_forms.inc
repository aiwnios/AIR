/* Operand shapes for the straight-line SSE, VEX and EVEX instruction forms
 * used by AIRcc's checked-in x86 intrinsic headers. Do not equate destination
 * width with vector length: converting/concentrating forms often disagree. */
/* Kinds 1..11 are register classes (8 is immediate); adding 16
 * permits the ModR/M memory alternative. Memory-only=16, VSIB=33..35
 * (X/Y/Z indices), 37/38=index encoded in immediate high nibble.
 * Mask permission, zeroing, compulsory masking, embedded RC, SAE and
 * the two unique-register policies occupy controls bits 0 through 6. */
typedef struct {
  const char *name;
  uint8_t count, kinds[4], memory_bytes, broadcast_bytes, controls;
  AirIasFields fields;
  uint8_t predicate; /* fixed trailing cmp immediate plus 1; zero if absent */
  uint32_t fixed3; /* complete three-byte zero-operand instruction, little endian */
} HeaderForm;
static const HeaderForm header_forms[] = {
#include "x64_header_rows.inc"
};
#define HEADER_N (sizeof header_forms / sizeof *header_forms)

unsigned air_x64_header_form(const char *m,bool fold) {
  unsigned lo=0, hi=HEADER_N;
  while(lo<hi){
    unsigned k=lo+(hi-lo)/2;
    if(vex_name_cmp(m,header_forms[k].name,fold)>0)lo=k+1;
    else hi=k;
  }
  return lo<HEADER_N && !vex_name_cmp(m,header_forms[lo].name,fold)?lo+1:0;
}
static bool header_shape(const HeaderForm *f,const AssemblairInsn *i) {
  if(i->count!=f->count)return false;
  if(f->fixed3)return !i->mask.number&&!i->mask.zero&&!i->broadcast.count&&!i->round_mode;
  const AirIasFields *e=&f->fields;
  unsigned lim=e->family==AIR_PREFIX_EVEX?32:16;
  bool mem=i->arg[e->rm].kind==ASSEMBLAIR_MEMORY;
  uint32_t seen=0;
  for(unsigned n=0;n<i->count;n++) {
    unsigned shape=f->kinds[n];
    const AssemblairOperand *a=i->arg+n;
    if(a->kind==ASSEMBLAIR_MEMORY) {
      if(shape>=33&&shape<=35){
        const AssemblairMemory *m=&a->memory;
        if(m->vector_index_width!=(8u<<(shape-32))||m->index<0||(unsigned)m->index>=lim||
           m->base< -1||m->base>=16||m->rip_relative||m->rip_symbol[0]||
           (m->scale!=1&&m->scale!=2&&m->scale!=4&&m->scale!=8)||
           m->displacement<INT32_MIN||m->displacement>INT32_MAX||m->disp_width!=ASSEMBLAIR_DISP_AUTO)return false;
        uint32_t bit=UINT32_C(1)<<m->index;
        if((f->controls&64)&&(seen&bit))return false;
        seen|=bit;continue;
      }
      if(!(shape&16) || !typed_memory(&a->memory) ||
         (e->family==AIR_PREFIX_EVEX && a->memory.disp_width==ASSEMBLAIR_DISP8))return false;
      continue;
    }
    if(shape>=33&&shape<=35)return false;
    if(shape==37||shape==38){
      if(!typed_vector(a,shape==37?16:32,16))return false;
      continue;
    }
    if(a->kind==ASSEMBLAIR_VECTOR&&(f->controls&96)){
      if(a->vec.number>=lim)return false;
      uint32_t bit=UINT32_C(1)<<a->vec.number;
      if(seen&bit)return false;
      if(!n||(f->controls&64))seen|=bit;
    }
    switch(shape&15){
    case 1:case 2:case 3: if(!typed_vector(a,8u<<(shape&15),lim))return false;break;
    case 4:if(a->kind!=ASSEMBLAIR_MASK_REGISTER||a->gpr.number>7)return false;break;
    case 5:case 6:case 7:case 9:{
      unsigned w=(shape&15)==5?4:(shape&15)==6?8:(shape&15)==7?2:1;
      if(!typed_gpr(a,w))return false;
      break;
    }
    case 11:if(!typed_vector(a,16,1))return false;break; /* implicit XMM0 */
    case 10:if(a->kind!=ASSEMBLAIR_MMX_REGISTER||a->gpr.number>7)return false;break;
    case 8:if(a->kind!=ASSEMBLAIR_IMMEDIATE||!fits(a->immediate,1))return false;break;
    default:return false;
    }
  }
  if(i->mask.number){
    if(!(f->controls&1)||i->mask.operand||i->mask.number>7)return false;
    if(i->mask.zero && (!(f->controls&2)||i->arg[0].kind==ASSEMBLAIR_MEMORY))return false;
  } else if(i->mask.zero||(f->controls&4))return false;
  if(i->broadcast.count && (!mem || i->broadcast.operand!=e->rm || !f->broadcast_bytes ||
      (unsigned)i->broadcast.count*f->broadcast_bytes!=f->memory_bytes))return false;
  if(i->round_mode && (mem || i->round_mode>5 ||
      !(f->controls & (i->round_mode==5?16:8))))return false;
  return true;
}
unsigned air_x64_select_header_form(const char *m,bool fold,const AssemblairInsn *i) {
  unsigned chosen=0, memory=0;
  for(unsigned k=air_x64_header_form(m,fold);k&&k<=HEADER_N;++k){
    const HeaderForm *f=header_forms+k-1;
    if(vex_name_cmp(m,f->name,fold))break;
    if(!header_shape(f,i))continue;
    if(f->count && i->arg[f->fields.rm].kind==ASSEMBLAIR_MEMORY && !i->broadcast.count) {
      /* A raw memory operand can't disambiguate e.g. two narrowing
       * source widths into XMM. Never quietly read an extra 16 bytes. */
      if(memory && f->memory_bytes!=memory)return 0;
      memory=f->memory_bytes;
    }
    if(!chosen)chosen=k;
  }
  return chosen;
}
static int encode_header(AirIasX64Insn *out,const AssemblairInsn *i) {
  const HeaderForm *f=header_forms+i->vector_form-1;
  if(f->fixed3){put(out,f->fixed3,3);return 1;}
  AirIasFields fields=f->fields;
  Operand lowered[4];
  const Operand *args[4];
  for(unsigned n=0;n<i->count;++n){
    lowered[n]=lower_typed(i->arg+n);
    if(lowered[n].kind==AIR_X64_OP_MASK)lowered[n].kind=AIR_X64_OP_REG;
    args[n]=lowered+n;
  }
  unsigned mask=i->mask.number|((unsigned)i->mask.zero<<7);
  if(i->round_mode){mask|=16;fields.l=i->round_mode==5?0:i->round_mode-1;}
  if(fields.imm>=0 && f->kinds[(unsigned)fields.imm]>=37){
    lowered[(unsigned)fields.imm].val=(unsigned)lowered[(unsigned)fields.imm].n<<4;
  }
  int ok=emit_fields_with_decor(out,&fields,args,mask,i->broadcast.count?f->broadcast_bytes:0);
  if(ok&&f->predicate)put(out,f->predicate-1,1);
  return ok;
}
