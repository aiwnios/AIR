#define _POSIX_C_SOURCE 200809L
/* Translate the C frontend's storage-and-CFG IR directly into AIR. No AST,
   external IR, or external C frontend participates in this pass. */
#include "cir.h"
#include "air/air.h"
#include "air/block_tco.h"
#include <limits.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *name; uint32_t hash; bool cell; } Sym;
typedef struct {size_t at;int reg,offset;} Cfi;
typedef struct {size_t at;unsigned id;} DebugRow;
typedef struct {FILE *out; Strs paths;} DebugFiles;
typedef struct {
  Sym *data; unsigned len,cap; unsigned *slots; size_t nslots;
  const char **local_data; size_t nlocal;
} Names;

/* Only definitions that this module emits with ELF local binding qualify.
 * Skip file-level assembler (it can change binding), weak declarations, TLS,
 * aliases and data with named sections. Like explicit sections, retain can
 * put a local definition outside the usual signed RIP-relative range.
 * Never infer linkage from a spelling. */
static int cmp_local_name(const void *p,const void *q) {
  return strcmp(*(const char *const *)p,*(const char *const *)q);
}
static void index_local_data(Names *s,const CirModule *m) {
  if(!m->ndata)return;
  s->local_data=fe_alloc(m->ndata*sizeof *s->local_data);
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=&m->data[j];
    if(!d->internal || d->weak || d->tls || d->section || d->retain)continue;
    bool bound=true;
    for(size_t k=0;k<m->nlinks;k++)
      if(!strcmp(d->name,m->links[k].name)){bound=false;break;}
    if(bound)s->local_data[s->nlocal++]=d->name;
  }
  if(s->nlocal>1)qsort(s->local_data,s->nlocal,sizeof *s->local_data,cmp_local_name);
}
static bool is_local_data(const Names *s,const char *name) {
  size_t lo=0,hi=s->nlocal;
  while(lo<hi){
    size_t i=lo+(hi-lo)/2; int cmp=strcmp(name,s->local_data[i]);
    if(!cmp)return true;
    if(cmp<0)hi=i;else lo=i+1;
  }
  return false;
}
typedef struct {
  unsigned block,av,var;
  CirId entry_writer;
  int fixed_frame_offset;
  unsigned materialized_block;
  bool fixed_frame;
  bool exported,entry_candidate,entry_read,virtual_local;
  uint8_t private_bytes;
  bool entry_pointer, reject_pointer;
  CirType type;
} Value;
struct AsmPlacement;
typedef struct PlacementMark {
  struct PlacementMark *next;
  unsigned raw,serial,len;
  SrcLoc loc;
  unsigned alignment,phase;
} PlacementMark;
struct RawPhase;
typedef struct FrameAsmRef {struct FrameAsmRef *next;unsigned raw_index;const char *symbol;int64_t offset;} FrameAsmRef;
typedef struct {
  AirFunction f; const CirFn *src; Names *symbols; Value *values;
  unsigned *blockmap,*args,cur; SrcLoc at; const CirModule *module;
  const char **raw_text;unsigned raw_cap;FrameAsmRef *frame_asm_refs;
  struct RawPhase *raw_phases;
  const struct AsmPlacement *placement;
  PlacementMark *placement_marks,**asm_proof;
  unsigned retbuf,alloca_floor;bool memret,prefer_c_fallthrough;
  bool forward_local_stores,promote_entry_locals,scalar_mem2reg,scoped_mem2reg;
  unsigned promoted_locals;
  bool rematerialize_frame;
  CirId stored_local;
  unsigned stored_value;
  CirType stored_type;
  CirCodeModel code_model;
  unsigned fn_align;bool verbose_asm,function_sections;
  unsigned *param_slot,*param_abi;
  Cfi *cfi;unsigned ncfi,cficap;
  DebugFiles *debug;
  SrcLoc *debug_locs;unsigned ndebug_locs,debug_loc_cap;
  DebugRow *debug_rows;unsigned ndebug_rows,debug_row_cap;
} Fn;

static void *more(void *base,unsigned *cap,unsigned need,size_t size) {
  if(need<=*cap)return base;
  unsigned n=*cap?*cap:16;
  while(n<need){if(n>UINT_MAX/2)fe_error((SrcLoc){0},"CIR backend capacity overflow");n*=2;}
  if(n>SIZE_MAX/size)fe_error((SrcLoc){0},"CIR backend storage overflow");
  base=realloc(base,n*size);if(!base)fe_error((SrcLoc){0},"out of memory compiling CIR");
  *cap=n;return base;
}
/* Keep first-seen IDs (and the assembly/relocation order) in data. The
 * optional lookup index contains IDs plus one, never movable Sym pointers. */
static void grow_symbols(Names *s) {
  if(s->nslots>SIZE_MAX/2/sizeof *s->slots)
    fe_error((SrcLoc){0},"CIR backend symbol index overflow");
  size_t cap=s->nslots?2*s->nslots:32;
  unsigned *slots=fe_alloc(cap*sizeof *slots);
  for(unsigned i=0;i<s->len;i++) {
    size_t at=s->data[i].hash&(cap-1);
    while(slots[at])at=(at+1)&(cap-1);
    slots[at]=i+1;
  }
  free(s->slots);s->slots=slots;s->nslots=cap;
}
static unsigned symbol(Names *s,const char *name,bool cell) {
  uint32_t hash=fe_name_hash(name)^(cell?UINT32_C(0x9e3779b9):0);
  size_t at=0;
  if(s->slots) {
    at=hash&(s->nslots-1);
    while(s->slots[at]) {
      unsigned i=s->slots[at]-1;
      if(s->data[i].hash==hash && s->data[i].cell==cell && !strcmp(s->data[i].name,name))return i;
      at=(at+1)&(s->nslots-1);
    }
  } else {
    for(unsigned i=0;i<s->len;i++)
      if(s->data[i].hash==hash && s->data[i].cell==cell && !strcmp(s->data[i].name,name))return i;
  }
  if(s->len==INT_MAX)fe_error((SrcLoc){0},"CIR backend symbol ID overflow");
  if((!s->slots && s->len==16) || (s->slots && s->len>=s->nslots-s->nslots/4)) {
    grow_symbols(s);
    at=hash&(s->nslots-1);
    while(s->slots[at])at=(at+1)&(s->nslots-1);
  }
  unsigned id=s->len;
  s->data=more(s->data,&s->cap,id+1,sizeof *s->data);
  s->data[s->len++]=(Sym){name,hash,cell};
  if(s->slots)s->slots[at]=id+1;
  return id;
}
static const CirType pointer_type={.kind=CIR_PTR,.bits=64,.size=8,.align=8};
static bool empty_abi(CirType t){return t.kind==CIR_AGG&&!t.size;}
static bool bymemory(CirType t){return t.kind==CIR_AGG && (t.flags&CIR_BY_MEMORY);}
static bool awide(CirType t);
static unsigned reg_abi(CirType t){
  return t.kind==CIR_AGG?t.abi:awide(t)?AIR_ABI_INTEGER|(AIR_ABI_INTEGER<<2):0;
}
static bool byref(CirType t){return bymemory(t)||reg_abi(t);}
typedef struct {unsigned gp,sse;} AbiBank;
static unsigned alloc_regabi(AbiBank *b,CirType t){
  if(empty_abi(t))return 0;
  unsigned abi=reg_abi(t),gp=0,sse=0;
  if(air_x87_result_slots(abi))return 0; /* x87 values use memory on input. */
  if(abi==AIR_ABI_SSE128){if(b->sse==8)return 0;b->sse++;return abi;}
  if(abi){
    for(unsigned a=abi;a;a>>=2){gp+=(a&3)==AIR_ABI_INTEGER;sse+=(a&3)==AIR_ABI_SSE;}
    if(b->gp+gp>6||b->sse+sse>8)return 0; /* rollback the complete object */
    b->gp+=gp;b->sse+=sse;return abi;
  }
  if(!bymemory(t)){
    if(t.kind==CIR_FLOAT){if(b->sse<8)b->sse++;}
    else if(b->gp<6)b->gp++;
  }
  return 0;
}
static bool fp(CirType t){return t.kind==CIR_FLOAT;}
static bool uns(CirType t){return t.kind==CIR_PTR || (t.flags&CIR_UNSIGNED);}
static AirType word(Fn *s,CirType t) {
  if(awide(t))return AIR_U64; /* private address of the full two-limb value */
  if(fp(t)){if(t.bits==32)return AIR_F32;if(t.bits==64)return AIR_F64;}
  else if(t.kind==CIR_VOID)return AIR_U64;
  else if(t.kind==CIR_PTR || byref(t) || empty_abi(t) || (t.kind==CIR_INT && t.bits && t.bits<=64))return uns(t)?AIR_U64:AIR_I64;
  fe_error(s->at,"CIR backend: unsupported scalar ABI in %s (kind %u, %u bits)",s->src->name,t.kind,t.bits);
}
static unsigned debug_location(Fn *s){
  if(!s->debug||!s->at.path||!s->at.line)return 0;
  if(s->ndebug_locs){
    SrcLoc prev=s->debug_locs[s->ndebug_locs-1];
    if(prev.path==s->at.path&&prev.line==s->at.line&&prev.column==s->at.column)
      return s->ndebug_locs;
  }
  s->debug_locs=more(s->debug_locs,&s->debug_loc_cap,
                     s->ndebug_locs+1,sizeof *s->debug_locs);
  s->debug_locs[s->ndebug_locs++]=s->at;
  return s->ndebug_locs;
}
static unsigned put(Fn *s,AirOp op,AirType type,unsigned a,unsigned b,int aux,uint64_t imm) {
  AirFunction *f=&s->f;
  if(f->nv==AIR_MAX_VALUES)fe_error(s->at,"AIR value limit exceeded in %s",s->src->name);
  f->v=more(f->v,&f->vcap,f->nv+1,sizeof *f->v);
  f->v[f->nv]=(AirValue){.op=op,.type=type,.a=a,.b=b,.aux=aux,.imm=imm,.line=(int)s->at.line,.debug_location=debug_location(s)};return f->nv++;
}
static unsigned rawimm(Fn *s,uint64_t n){return put(s,AIR_IMM,AIR_U64,0,0,0,n);}
static unsigned truth(Fn *s,unsigned a,CirType t){
  AirType at=word(s,t);unsigned z=put(s,AIR_IMM,at,0,0,0,0);
  return put(s,fp(t)?AIR_FCMP:AIR_ICMP,AIR_U64,a,z,AIR_CC_NE,0);
}
/* Integer temporaries are canonical sign/zero-extended words. This also covers
   non-power-of-two _BitInt widths, which cannot use a normal byte extension. */
static unsigned normalize(Fn *s,unsigned a,CirType t) {
  if(t.kind!=CIR_INT||t.bits>=64)return a;
  if(t.flags&CIR_BOOL)return put(s,AIR_ICMP,AIR_U64,a,rawimm(s,0),AIR_CC_NE,0);
  if(t.bits==8||t.bits==16||t.bits==32)return put(s,uns(t)?AIR_ZEXT:AIR_SEXT,word(s,t),a,0,t.bits/8,0);
  if(uns(t))return put(s,AIR_AND,AIR_U64,a,rawimm(s,(UINT64_C(1)<<t.bits)-1),0,0);
  unsigned shift=rawimm(s,64-t.bits);unsigned left=put(s,AIR_SHL,AIR_I64,a,shift,0,0);
  return put(s,AIR_SAR,AIR_I64,left,shift,0,0);
}
/* A SysV _Bool argument/return uses bit 0; bits 1..7 are zero and the
   remaining carrier bits are unspecified. A C truth conversion, unlike
   this ABI canonicalization, must look at the whole original value. */
static unsigned normalize_abi(Fn *s,unsigned a,CirType t) {
  if(t.flags&CIR_BOOL)return put(s,AIR_AND,AIR_U64,a,rawimm(s,1),0,0);
  return normalize(s,a,t);
}
static unsigned get(Fn *s,CirId id) {
  if(!id||id>=s->src->next_id||!s->values[id].block)fe_error(s->at,"CIR backend: undefined value %u",id);
  Value *v=&s->values[id];
  if(v->block==s->cur)return v->av;
  if(v->fixed_frame) {
    /* Fixed entry objects keep their RBP-relative identity through calls
       and branches. Recreate this address instead of giving it a vreg
       home and loading that pointer before each dereference. */
    if(v->materialized_block!=s->cur) {
      v->av=put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,(uint64_t)(int64_t)v->fixed_frame_offset);
      v->materialized_block=s->cur;
    }
    return v->av;
  }
  s->f.vars[v->var].uses++;
  return put(s,AIR_VGET,word(s,v->type),0,0,0,v->var);
}
static void save(Fn *s,CirId id,unsigned a){
  if(!id)return;
  Value *v=&s->values[id];v->av=a;
  if(v->exported){s->f.vars[v->var].uses++;put(s,AIR_VSET,word(s,v->type),a,0,0,v->var);}
}
static void export_if(Fn *s,unsigned from,CirId id) {
  if(!id)return;
  Value *v=&s->values[id];if(v->block!=from)v->exported=true;
}
/* Only complete ordinary integer/pointer loads and stores are candidates.
   Odd-width integers, _Bool, atomics, floats, and aggregate slot pieces use
   other storage/normalization contracts. */
static bool forwarded_type(CirType t){
  return (t.kind==CIR_INT||t.kind==CIR_PTR)&&!(t.flags&~CIR_UNSIGNED)&&
         (t.bits==8||t.bits==16||t.bits==32||t.bits==64)&&t.size==t.bits/8;
}
static bool same_forwarded_type(CirType a,CirType b){
  return a.kind==b.kind&&a.bits==b.bits&&a.size==b.size&&a.flags==b.flags;
}
/* A single ordinary store in the entry block can supply immutable SSA,
   including across loops/joins. Do not copy the slot address into AIR:
   export the *value* through the ordinary CIR-value path instead. */
static void entry_local_use(Fn *s,unsigned block,const CirInst *i){
  if(i->a&&s->values[i->a].entry_candidate){
    Value *v=&s->values[i->a];
    if(!v->private_bytes)v->entry_candidate=false;
    else if(i->op==CIR_STORE){
      if(block!=1||v->entry_writer||!same_forwarded_type(i->type,s->values[i->b].type))
        v->entry_candidate=false;
      else v->entry_writer=i->b;
    }else if(!v->entry_writer||
             !same_forwarded_type(i->type,s->values[v->entry_writer].type))
      v->entry_candidate=false;
    else v->entry_read=true;
  }
}
/* A private pointer initialized in the entry block has a reaching
   definition on every path, even if later stores change it. Unlike the
   single-writer entry optimization, keep those stores as AIR_VSETs.
   local_use separately rejects every escape, partial or volatile use. */
static void dispatch_pointer_use(Fn *s,bool entry,const CirInst *i){
  if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)return;
  Value *v=&s->values[i->a];
  if(!v->fixed_frame||!v->private_bytes||v->reject_pointer)return;
  if(i->type.kind!=CIR_PTR||!same_forwarded_type(v->type,i->type)||
     (i->op==CIR_STORE&&!same_forwarded_type(i->type,s->values[i->b].type))||
     (!v->entry_pointer&&(!entry||i->op!=CIR_STORE)))
    v->reject_pointer=true;
  else v->entry_pointer=true;
}
static void local_use(Fn *s,const CirInst *i){
  /* Slot identity is a CIR_LOCAL definition, not an address that happens
     to compare equal after a cast. Reject any capture/derived use, or a
     direct access with a partial, volatile, or otherwise different size. */
  if(i->a){
    Value *v=&s->values[i->a];
    if((i->op!=CIR_LOAD&&i->op!=CIR_STORE)||
       !forwarded_type(i->type)||v->private_bytes!=i->type.size)v->private_bytes=0;
  }
  if(i->b)s->values[i->b].private_bytes=0;
  for(size_t n=0;n<cir_nargs(i);n++)s->values[cir_arg(i,n)].private_bytes=0;
  const CirAsm *ca=cir_assembly(i);
  if(ca)for(size_t n=0;n<ca->nops;n++){
    s->values[ca->ops[n].address].private_bytes=0;
    s->values[ca->ops[n].value].private_bytes=0;
  }
}
static unsigned frame(Fn *s,uint64_t size,uint64_t align) {
  if(!align)align=1;
  if((align&(align-1))||align>INT_MAX||size>INT_MAX)fe_error(s->at,"CIR backend: invalid stack object");
  /* AIR's frame base is guaranteed word-aligned, but may be 8 mod 16.
     Overallocate larger-alignment locals and round their addresses at runtime. */
  uint64_t need=(unsigned)s->f.frame_size+size+(align>8?align-1:0);
  need=(need+7)&~UINT64_C(7);
  if(need>INT_MAX/2)fe_error(s->at,"CIR backend: stack frame too large");
  s->f.frame_size=(int)need;
  unsigned addr=put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,(uint64_t)-(int64_t)need);
  if(align>8){
    addr=put(s,AIR_ADD,AIR_U64,addr,rawimm(s,align-1),0,0);
    addr=put(s,AIR_AND,AIR_U64,addr,rawimm(s,-align),0,0);
  }return addr;
}
static unsigned cast(Fn *s,unsigned a,CirType from,CirType to) {
  if(to.flags&CIR_BOOL)return truth(s,a,from);
  AirType t=word(s,to);
  if(fp(to)&&fp(from))return to.bits==from.bits?a:put(s,AIR_FCONVERT,t,a,0,0,0);
  if(fp(to))return put(s,uns(from)?AIR_U2F:AIR_I2F,t,a,0,0,0);
  if(fp(from))a=put(s,uns(to)?AIR_F2U:AIR_F2I,t,a,0,0,0);
  return normalize(s,a,to);
}
static AirStackArg memory_arg(Fn *s,CirType t){
  if(t.align>16 || !t.size || t.size>INT_MAX/4)fe_error(s->at,"unsupported alignment or size for SysV memory argument");
  /* Even typedefs with reduced object alignment need a full aligned
     SSEUP carrier when no XMM register is available. */
  return (AirStackArg){.size=t.size,.align=t.abi==AIR_ABI_SSE128?16:t.align};
}
static unsigned byte_offset(Fn *s,unsigned base,unsigned off){
  return off?put(s,AIR_ADD,AIR_U64,base,rawimm(s,off),0,0):base;
}
static unsigned read_abi_word(Fn *s,unsigned addr,unsigned off,unsigned n,unsigned cls){
  if(n>8)n=8;
  unsigned val=0;
  for(unsigned j=0;j<n;){
    unsigned rem=n-j,w=rem>=8?8:rem>=4?4:rem>=2?2:1;
    unsigned x=put(s,AIR_LOAD,AIR_U64,byte_offset(s,addr,off+j),0,(int)w,0);
    if(j){
      x=put(s,AIR_SHL,AIR_U64,x,rawimm(s,j*8),0,0);
      val=put(s,AIR_OR,AIR_U64,val,x,0,0);
    }else val=x;
    j+=w;
  }
  return cls==AIR_ABI_SSE?put(s,AIR_BITCAST_I2F,AIR_F64,val,0,0,0):val;
}
static void arg_push(Fn *s,AirCallArg arg){
  AirFunction *f=&s->f;
  f->call_args=more(f->call_args,&f->call_argcap,f->ncall_args+1,sizeof *f->call_args);
  f->call_args[f->ncall_args++]=arg;
}
static unsigned call(Fn *s,const char *sym,unsigned addr,unsigned *args,CirType *types,size_t argc,CirType ret,bool variadic,size_t nfixed) {
  AirFunction *f=&s->f;
  bool hidden=bymemory(ret)&&!air_x87_result_slots(ret.abi),empty_ret=empty_abi(ret);
  unsigned start=f->ncall_args,abi=reg_abi(ret);
  AbiBank bank={.gp=hidden};
  unsigned result=0;
  int32_t result_slot=0;
  if(hidden){
    unsigned dst=frame(s,ret.size,ret.align);
    arg_push(s,(AirCallArg){.val=dst});ret=pointer_type;
  }else if(abi){
    /* The ABI spill uses the raw frame displacement. x87 loads/stores
       do not require a 16-byte aligned temporary. */
    result=frame(s,abi==AIR_ABI_COMPLEX_X87?32:16,8);
    result_slot=(int32_t)f->v[result].imm;
    ret=pointer_type;
  }
  unsigned fixed_slots=f->ncall_args-start; /* implicit sret is a fixed pointer */
  for(size_t i=0;i<argc;i++){
    /* Evaluation already happened in CIR; zero-sized values use no ABI slot. */
    if(empty_abi(types[i]))continue;
    (void)word(s,types[i]);unsigned a=alloc_regabi(&bank,types[i]);
    if(a==AIR_ABI_SSE128){
      arg_push(s,(AirCallArg){.val=args[i],.is_f64=AIR_ARG_XMM128});
    }else if(a){
      for(unsigned j=0;a;a>>=2,j++)if(a&3){
        unsigned x=read_abi_word(s,args[i],8*j,types[i].size-8*j,a&3);
        arg_push(s,(AirCallArg){.val=x,.is_f64=(a&3)==AIR_ABI_SSE});
      }
    }else {
      AirCallArg a1={.val=args[i],.is_f64=fp(types[i])};
      if(byref(types[i]))a1.on_stack=memory_arg(s,types[i]);
      arg_push(s,a1);
    }
    if(i<nfixed)fixed_slots=f->ncall_args-start;
  }
  f->calls=more(f->calls,&f->callcap,f->ncalls+1,sizeof *f->calls);
  unsigned ci=f->ncalls++;
  f->calls[ci]=(AirCall){.arg_start=start,.nargs=f->ncall_args-start,.ret_f64=fp(ret),.is_short=!!sym,
    .short_data_idx=sym?(int)symbol(s->symbols,sym,false):0,.is_vararg=variadic,.vararg_fixed=variadic?fixed_slots:0,
    .sysv_ret_abi=(uint8_t)abi,.sysv_ret_offset=result_slot};
  unsigned value=put(s,AIR_CALL,word(s,ret),addr,0,(int)ci,0);
  return abi?result:empty_ret?frame(s,1,ret.align):normalize_abi(s,value,ret);
}
static unsigned copy_object(Fn *s,CirType t,unsigned dst,unsigned src) {
  if(!t.size)return dst;
  if(t.size<=128){put(s,AIR_MEMCPY_SMALL,AIR_U64,dst,src,0,t.size);return dst;}
  CirType st={.kind=CIR_INT,.bits=64,.size=8,.align=8,.flags=CIR_UNSIGNED};
  unsigned vals[]={dst,src,rawimm(s,t.size)};CirType ty[]={pointer_type,pointer_type,st};
  return call(s,"memmove",0,vals,ty,3,pointer_type,false,0);
}
static unsigned mem_width(Fn *s,CirType t) {
  unsigned n=t.size;
  if(n!=1&&n!=2&&n!=4&&n!=8)fe_error(s->at,"CIR backend: unsupported scalar memory width %u",n);
  return n;
}
#include "cir_air_asm_placement.inc"
#include "cir_air_asm_proof.inc"
#include "cir_air_asm.inc"
#include "cir_air_bit_intrinsics.inc"
#include "cir_air_wide.inc"
#include "cir_air_va.inc"
#include "cir_air_overflow.inc"
#include "cir_air_atomic.inc"
static unsigned widen_abi(Fn *s,unsigned p,CirType t){
  if(awide(t))return whome(s,wnorm(s,wread(s,p),t),t);
  return p;
}
/* Publish the ELF spelling at exactly the native block offset selected by
   AIR. A marker consumes no instruction bytes and never reassembles code. */
static void mark_elf_label(Fn *s,const char *sym){
  AirFunction *f=&s->f;unsigned idx=f->nasms;
  f->asms=more(f->asms,&f->asmcap,idx+1,sizeof *f->asms);
  s->raw_text=more(s->raw_text,&s->raw_cap,idx+1,sizeof *s->raw_text);
  size_t n=strlen(sym);char *text=fe_alloc(n+2);
  memcpy(text,sym,n);text[n]=':';
  s->raw_text[idx]=text;
  f->asms[idx]=(AirRawAsm){.bytes=(const unsigned char *)"",.reloc_start=idx,.nrelocs=1};
  f->nasms++;put(s,AIR_RAW_ASM,AIR_U64,0,0,(int)idx,0);
}
static unsigned lower(Fn *s,const CirInst *i) {
  if(s->stored_local){
    bool forward=i->op==CIR_LOAD&&s->stored_local==i->a&&same_forwarded_type(s->stored_type,i->type);
    /* One immediately following access at a time; don't cross a call,
       inline asm, another memory use, or any other instruction. */
    s->stored_local=0;
    if(forward)return normalize(s,s->stored_value,i->type);
  }
  if(i->op==CIR_LOCAL&&s->values[i->id].virtual_local)return 0;
  if((i->op==CIR_LOAD||i->op==CIR_STORE)&&s->values[i->a].virtual_local){
    Value *v=&s->values[i->a];
    s->f.vars[v->var].uses++;
    AirType type=word(s,v->type);
    if(i->op==CIR_LOAD)return put(s,AIR_VGET,type,0,0,0,v->var);
    unsigned value=normalize(s,get(s,i->b),v->type);
    put(s,AIR_VSET,type,value,0,0,v->var);
    return 0;
  }
  if(i->op==CIR_LOCAL&&s->values[i->id].entry_writer)return 0;
  if((i->op==CIR_LOAD||i->op==CIR_STORE)&&s->values[i->a].entry_writer)
    return i->op==CIR_LOAD?normalize(s,get(s,s->values[i->a].entry_writer),i->type):0;
  if(i->op==CIR_OVERFLOW){
    unsigned a=get(s,i->a),b=get(s,i->b);return lower_overflow(s,i,a,b);
  }
  unsigned wide_result=0;if(wlower(s,i,&wide_result))return wide_result;
  CirType t=i->type,l=i->a?s->values[i->a].type:(CirType){0};
  unsigned a=i->a?get(s,i->a):0,b=i->b?get(s,i->b):0;
  AirType at=(i->op==CIR_COPY)?AIR_U64:word(s,t);
  AirOp op=AIR_NOP;
  switch(i->op) {
  case CIR_ASM:return lower_asm(s,i);
  case CIR_GNU_SETJMP:case CIR_GNU_LONGJMP:return lower_gnu_jump(s,i,a);
  case CIR_VECTOR_MOVEMASK:return put(s,AIR_X64_V128_MOVEMASK,AIR_U64,a,0,0,0);
  case CIR_X64_BMI:
    if(air_x64_bmi_operation((unsigned)i->imm)==AIR_BMI_TZCNT)
      return put(s,AIR_X64_TZCNT,AIR_U64,a,0,(int)air_x64_bmi_width((unsigned)i->imm),0);
    return put(s,AIR_X64_BMI,AIR_U64,a,b,(int)i->imm,0);
  case CIR_X64_CRC32:return put(s,AIR_X64_CRC32,AIR_U64,a,b,(int)i->imm,0);
  case CIR_VECTOR_MOVNTDQ:{
    CirType src=s->values[i->b].type;
    if(l.kind!=CIR_PTR||(src.kind!=CIR_PTR&&(src.kind!=CIR_AGG||src.abi!=AIR_ABI_SSE128)))
      fe_error(i->loc,"CIR: invalid non-temporal vector store operands");
    put(s,AIR_X64_V128_MOVNTDQ,AIR_U64,a,b,0,0);return 0;
  }
  case CIR_VECTOR_BITWISE:{
    unsigned dst=frame(s,16,16);
    unsigned out=put(s,AIR_V128_BIN_MEM,AIR_U64,dst,a,
      i->imm==0?AIR_VEC_AND:i->imm==1?AIR_VEC_OR:AIR_VEC_XOR,0);
    s->f.v[out].c=b;return out;
  }
  case CIR_VECTOR_CMP:case CIR_VECTOR_SHR_BYTES:{
    unsigned dst=frame(s,16,16);
    unsigned out=put(s,i->op==CIR_VECTOR_CMP?AIR_X64_V128_CMP:AIR_X64_V128_SHR_BYTES,
                     AIR_U64,dst,a,(int)i->imm,0);
    if(i->op==CIR_VECTOR_CMP)s->f.v[out].c=b;
    return out;
  }
  case CIR_LABEL_MARK:mark_elf_label(s,i->sym);return 0;
  case CIR_LABEL_ADDR:return put(s,AIR_LADDR,AIR_U64,0,0,(int)s->blockmap[i->yes],0);
  case CIR_RETURN_ADDRESS:case CIR_FRAME_ADDRESS:{
    if(i->imm>=AIR_MAX_VALUES)fe_error(s->at,"frame address depth exceeds native instruction budget");
    /* A physical x86-64 SysV frame is different from AIR's logical object
       base. RBP is reserved by the x64 layout; for level zero make sure
       even a leaf establishes it. Outer callers must have kept their
       frame-pointer chain live (e.g. with -fno-omit-frame-pointer). */
    if(s->f.extra_frame<8)s->f.extra_frame=8;
    unsigned fp=put(s,AIR_PIN_GET,AIR_U64,0,0,5 /* rbp */,0);
    for(unsigned n=0;n<i->imm;n++)fp=put(s,AIR_LOAD,AIR_U64,fp,0,8,0);
    /* SysV CALL saves the continuation one word above saved RBP. Never
       walk an outer frame for depth zero, even for an unframed caller. */
    if(i->op==CIR_RETURN_ADDRESS)
      return put(s,AIR_LOAD,AIR_U64,wop(s,AIR_ADD,fp,rawimm(s,8)),0,8,0);
    return fp;
  }
  case CIR_BIT_INTRINSIC:return bit_word(s,(FeBitOp)i->imm,a,l);
  case CIR_VA_START:put(s,AIR_SYSV_VA_START,AIR_U64,a,0,0,0);return 0;
  case CIR_VA_COPY:put(s,AIR_MEMCPY_SMALL,AIR_U64,a,b,0,24);return 0;
  case CIR_VA_END:return 0;
  case CIR_VA_ARG:return va_arg_address(s,a,*i->va_type);
  case CIR_PARAM:return awide(t)?widen_abi(s,s->args[i->imm],t):normalize_abi(s,s->args[i->imm],t);
  case CIR_STACK_SAVE:return put(s,AIR_STACK_SAVE,AIR_U64,0,0,0,0);
  case CIR_STACK_RESTORE:
    if(s->src->has_alloca){
      /* A scope may release its VLAs only above the most recent alloca.
         The recorded floor is actual RSP, including outgoing argument space. */
      s->f.vars[s->alloca_floor].uses++;
      unsigned floor=put(s,AIR_VGET,AIR_U64,0,0,0,s->alloca_floor);
      unsigned cond=put(s,AIR_ICMP,AIR_U64,a,floor,AIR_CC_ULT,0);
      unsigned selected=put(s,AIR_SELECT,AIR_U64,cond,a,0,0);
      s->f.v[selected].c=floor;a=selected;
    }
    put(s,AIR_STACK_RESTORE,AIR_U64,a,0,0,0);return 0;
  case CIR_ALLOCA:{
    unsigned p=put(s,AIR_STACK_ALLOC,AIR_U64,a,0,16,0);
    unsigned rsp=put(s,AIR_STACK_SAVE,AIR_U64,0,0,0,0);
    s->f.vars[s->alloca_floor].uses++;
    put(s,AIR_VSET,AIR_U64,rsp,0,0,s->alloca_floor);return p;
  }
  case CIR_VLA_ALLOC:return put(s,AIR_STACK_ALLOC,AIR_U64,a,0,(int)i->hi,0);
  case CIR_CONST:return normalize(s,put(s,AIR_IMM,at,0,0,0,i->imm),t);
  case CIR_FCONST:return put(s,AIR_IMM,at,0,0,0,i->imm);
  case CIR_LOCAL:{
    unsigned addr=frame(s,i->imm,i->hi);
    if(s->values[i->id].fixed_frame)
      s->values[i->id].fixed_frame_offset=-s->f.frame_size;
    return addr;
  }
  case CIR_TLS_ADDR:{
    AirFunction *f=&s->f;
    if(s->code_model==CIR_ABSOLUTE_KERNEL)
      fe_error(s->at,"ELF TLS addresses are unsupported with the kernel code model");
    f->calls=more(f->calls,&f->callcap,f->ncalls+1,sizeof *f->calls);
    unsigned idx=f->ncalls++;
    f->calls[idx]=(AirCall){.is_short=1,.x64_tls_gd=1,
      .short_data_idx=(int)symbol(s->symbols,"__tls_get_addr",false),
      .tls_gd_data_idx=(int)symbol(s->symbols,i->sym,false)};
    return put(s,AIR_CALL,AIR_U64,0,0,(int)idx,0);
  }
  case CIR_SYMBOL:{
    if(s->code_model!=CIR_PIC)
      return put(s,AIR_X64_ABS_ADDR32,s->code_model==CIR_ABSOLUTE_KERNEL?AIR_I64:AIR_U64,
                 0,0,(int)symbol(s->symbols,i->sym,false),i->sym_imm);
    const CirVisibility *vis=cir_symbol_visibility(s->module,i->sym);
    /* A required hidden definition binds within the output ELF image.
       Address it at the use site, without an absolute pointer slot. An
       undefined weak reference can resolve to the absolute zero address
       and needs the ordinary ELF slot path even when it is hidden. */
    if((vis&&!vis->weak_undefined&&
        (vis->visibility==FE_VIS_HIDDEN||vis->visibility==FE_VIS_INTERNAL)) ||
       (!vis&&is_local_data(s->symbols,i->sym)))
      return put(s,AIR_DATA_ADDR,AIR_U64,0,0,(int)symbol(s->symbols,i->sym,false),i->sym_imm);
    /* An explicit read-only address slot gives the linker a PIC-compatible
       reference even for preemptible or undefined ELF objects/functions. */
    unsigned addr=put(s,AIR_DATA_ADDR,AIR_U64,0,0,(int)symbol(s->symbols,i->sym,true),0);
    return put(s,AIR_LOAD,AIR_U64,addr,0,8,0);
  }
  case CIR_ATOMIC_OP:return lower_atomic(s,i,a,b);
  case CIR_LOAD:{
    if(t.flags&CIR_SEG_MASK){
      unsigned n=mem_width(s,t);
      unsigned bits=put(s,AIR_X64_SEG_LOAD,AIR_U64,a,0,(int)(n|(!fp(t)&&!uns(t)?16:0)),(t.flags&CIR_SEG_GS)!=0);
      return fp(t)?put(s,AIR_BITCAST_I2F,at,bits,0,0,0):normalize(s,bits,t);
    }
    if(t.flags&CIR_ATOMIC)return aload(s,t,a);
    unsigned n=mem_width(s,t);
    a=put(s,AIR_LOAD,at,a,0,(int)(n|(fp(t)?32:!uns(t)?16:0)),0);
    return normalize(s,a,t);
  }
  case CIR_STORE:{
    unsigned n=mem_width(s,t);
    if(t.flags&CIR_SEG_MASK){
      if(fp(t))b=put(s,AIR_BITCAST_F2I,AIR_U64,b,0,0,0);
      put(s,AIR_X64_SEG_STORE,AIR_U64,a,b,(int)n,(t.flags&CIR_SEG_GS)!=0);
      return 0;
    }
    if(t.flags&CIR_ATOMIC){axchg(s,t,a,b);return 0;}
    put(s,AIR_STORE,AIR_U64,a,b,(int)(n|(fp(t)?32:0)),0);
    if(s->forward_local_stores&&s->values[i->a].private_bytes&&
       same_forwarded_type(t,s->values[i->b].type)){
      s->stored_local=i->a;s->stored_value=b;s->stored_type=t;
    }
    return 0;
  }
  case CIR_COPY:return copy_object(s,t,a,b);
  case CIR_CAST:return cast(s,a,l,t);
  case CIR_ADD: case CIR_PTRADD:op=fp(t)?AIR_FADD:AIR_ADD;break;
  case CIR_SUB:op=fp(t)?AIR_FSUB:AIR_SUB;break;
  case CIR_MUL:op=fp(t)?AIR_FMUL:AIR_MUL;break;
  case CIR_DIV:op=fp(t)?AIR_FDIV:uns(t)?AIR_UDIV:AIR_SDIV;break;
  case CIR_MOD:op=uns(t)?AIR_UMOD:AIR_SMOD;break;
  case CIR_SHL:op=AIR_SHL;break;
  case CIR_SHR:op=uns(t)?AIR_SHR:AIR_SAR;break;
  case CIR_AND:op=AIR_AND;break;
  case CIR_OR:op=AIR_OR;break;
  case CIR_XOR:op=AIR_XOR;break;
  case CIR_NEG:op=fp(t)?AIR_FNEG:AIR_NEG;break;
  case CIR_BNOT:op=AIR_BNOT;break;
  case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:{
    int cc=i->op==CIR_EQ?AIR_CC_EQ:i->op==CIR_NE?AIR_CC_NE:
      (int)(uns(l)?AIR_CC_ULT:AIR_CC_SLT)+(int)(i->op-CIR_LT);
    return put(s,fp(l)?AIR_FCMP:AIR_ICMP,AIR_U64,a,b,cc,0);
  }
  case CIR_CALL:{
    size_t nargs=cir_nargs(i);
    const CirId *cargs=cir_args(i);
    const CirType *ctypes=cir_arg_types(i);
    unsigned args_buf[16];CirType types_buf[16];
    unsigned *args=nargs>16?fe_alloc(nargs*sizeof *args):args_buf;
    CirType *types=nargs>16?fe_alloc(nargs*sizeof *types):types_buf;
    for(size_t n=0;n<nargs;n++){args[n]=get(s,cargs[n]);types[n]=ctypes?ctypes[n]:s->values[cargs[n]].type;}
    unsigned out;
    if(cir_ms_abi(i)){
      if(cir_variadic(i)||!(t.kind==CIR_VOID||t.kind==CIR_PTR||(t.kind==CIR_INT&&t.bits<=64)))
        fe_error(i->loc,"ms_abi calls require a fixed prototype and scalar integer/pointer result");
      AirFunction *f=&s->f;unsigned start=f->ncall_args;
      for(size_t n=0;n<nargs;n++){
        if(!(types[n].kind==CIR_PTR||(types[n].kind==CIR_INT&&types[n].bits<=64)))
          fe_error(i->loc,"unsupported ms_abi argument: only scalar integers and pointers are implemented");
        arg_push(s,(AirCallArg){.val=args[n]});
      }
      f->calls=more(f->calls,&f->callcap,f->ncalls+1,sizeof *f->calls);
      unsigned ci=f->ncalls++;
      f->calls[ci]=(AirCall){.arg_start=start,.nargs=f->ncall_args-start,.is_short=!!i->sym,
        .short_data_idx=i->sym?(int)symbol(s->symbols,i->sym,false):0,.x64_ms_abi=1};
      unsigned result=put(s,AIR_CALL,word(s,t),a,0,(int)ci,0);
      if(t.flags&CIR_BOOL)result=put(s,AIR_ZEXT,AIR_U64,result,0,1,0);
      out=normalize(s,result,t);
    }else{
      unsigned x=call(s,i->sym,a,args,types,nargs,t,cir_variadic(i),cir_nfixed(i));
      if(s->f.x64_skip_rax_setup&&cir_variadic(i)&&cir_private_direct_call(i))
        s->f.calls[s->f.ncalls-1].x64_skip_rax_setup=1;
      out=awide(t)?widen_abi(s,x,t):x;
    }
    if(nargs>16){free(args);free(types);}
    return out;
  }
  default:fe_error(s->at,"CIR backend: no value lowering for opcode %u",i->op);
  }
  return normalize(s,put(s,op,at,a,b,0,0),t);
}
static bool invert_for_fallthrough(const Fn *s,const CirInst *term,CirId next){
  /* Both edges still lead to the same original CIR blocks. Only omit the
     adapter's private jump block; no source or switch target is threaded. */
  return s->prefer_c_fallthrough&&term->yes==next&&term->no!=next;
}
#include "cir_air_mem2reg.inc"
#include "cir_air_scoped_mem2reg.inc"

static void prepare(Fn *s) {
  const CirFn *c=s->src;AirFunction *f=&s->f;
  bool private_frame_only=false,large_switch=false;
  if(c->gnu_setjmp){
    f->has_setjmp=f->x64_gnu_setjmp=1;
    s->forward_local_stores=s->rematerialize_frame=false;
  }
  s->promote_entry_locals=s->forward_local_stores&&!f->extra_frame&&
    !f->x64_cfi&&!c->variadic&&!c->has_alloca;
  s->values=calloc(c->next_id,sizeof *s->values);s->blockmap=calloc(c->len+1,sizeof *s->blockmap);
  if(!s->values||!s->blockmap)fe_error(s->at,"out of memory");
  for(size_t j=0;j<c->len;j++){
    const CirBlock *b=&c->blocks[j];s->blockmap[j+1]=f->nb++;
    const CirInst *term=&b->inst[b->len-1];
    /* Above the x64 small-switch tree limit, keeping a cursor in a
       callee-saved register can avoid a reload at each dispatch. */
    if(term->op==CIR_SWITCH&&term->dispatch->count>16)large_switch=true;
    /* When neither CIR successor is the next physical block, AIR JNZ
       requires a private jump block for its false edge. */
    if(term->op==CIR_BRANCH&&term->no!=j+2&&!invert_for_fallthrough(s,term,j+2))f->nb++;
    for(size_t k=0;k<b->len;k++){const CirInst *i=&b->inst[k];
      if(i->id){
        Value *v=&s->values[i->id];
        *v=(Value){.type=i->type,.block=(unsigned)j+1};
        v->fixed_frame=s->rematerialize_frame&&!j&&i->op==CIR_LOCAL&&i->hi<=8&&i->imm<=8;
        if(s->forward_local_stores&&i->op==CIR_LOCAL&&
           (i->imm==1||i->imm==2||i->imm==4||i->imm==8)){
          v->private_bytes=(uint8_t)i->imm;
          v->entry_candidate=j==0&&s->promote_entry_locals;
        }
      }
      /* Physical frame introspection exposes addresses not expressed in CIR. */
      if(i->op==CIR_FRAME_ADDRESS)s->forward_local_stores=false;
      if(cir_returns_twice(i)||i->op==CIR_ASM||i->op==CIR_FRAME_ADDRESS||
         i->op==CIR_RETURN_ADDRESS)
        s->rematerialize_frame=false;
      /* A computed goto can change which store reaches a load, but the
         address of a fixed entry slot is the same at every target.
         Require private slots here and keep value promotion disabled
         below: no successor or dominance information is needed. */
      if(i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR||i->op==CIR_INDIRECT_JUMP)
        private_frame_only=true;
      /* AIR does not carry the C volatile qualifier to native frame
         accesses. In a function with such accesses, only rematerialize
         slots whose complete use scan below proves ordinary, full-width
         loads/stores and no exposed address. Keep all other slots on
         their old address-export path, even if a cast adds volatility. */
      if((i->type.flags&CIR_VOLATILE)&&
         (i->op==CIR_LOAD||i->op==CIR_STORE||i->op==CIR_COPY))
        private_frame_only=true;
      if(!s->forward_local_stores||i->op==CIR_ASM||i->op==CIR_RETURN_ADDRESS||
         i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR||i->op==CIR_INDIRECT_JUMP||
         i->op==CIR_STACK_SAVE||i->op==CIR_STACK_RESTORE||i->op==CIR_VLA_ALLOC||
         (i->op==CIR_CALL&&(cir_returns_twice(i)||!i->sym)))
        s->promote_entry_locals=false;
    }
  }
  if(f->nb>AIR_MAX_BLOCKS)fe_error(s->at,"AIR block limit exceeded");
  f->block=calloc(f->nb,sizeof *f->block); f->bcap=f->nb;
  for(size_t j=0;j<c->len;j++)for(size_t k=0;k<c->blocks[j].len;k++){
    const CirInst *i=&c->blocks[j].inst[k];export_if(s,j+1,i->a);export_if(s,j+1,i->b);
    if(s->forward_local_stores)local_use(s,i);
    if(large_switch&&s->scoped_mem2reg)dispatch_pointer_use(s,j==0,i);
    if(s->promote_entry_locals)entry_local_use(s,j+1,i);
    for(size_t n=0;n<cir_nargs(i);n++)export_if(s,j+1,cir_arg(i,n));
    const CirAsm *ca=cir_assembly(i);
    if(ca)for(size_t n=0;n<ca->nops;n++){
      export_if(s,j+1,ca->ops[n].address);export_if(s,j+1,ca->ops[n].value);
    }
  }
  if(s->promote_entry_locals){
    for(unsigned n=1;n<c->next_id;n++){
      Value *v=&s->values[n];
      if(!v->entry_candidate||!v->entry_read||!v->private_bytes)v->entry_writer=0;
      else if(v->exported){
        /* Any interblock use of the local address now consumes only the
           store operand, whose entry definition dominates the read. */
        s->values[v->entry_writer].exported=true;v->exported=false;
      }
    }
  }
  if(s->promote_entry_locals){
    if(s->scoped_mem2reg)plan_scoped_mem2reg(s);
    else if(s->scalar_mem2reg)plan_scalar_mem2reg(s);
  }
  for(unsigned n=1;n<c->next_id;n++){
    Value *v=&s->values[n];
    if(!s->rematerialize_frame||!v->exported||v->virtual_local||v->entry_writer||
       (private_frame_only&&!v->private_bytes))v->fixed_frame=false;
    if(v->fixed_frame){
      v->exported=false;
      if(v->private_bytes&&v->entry_pointer&&!v->reject_pointer){
        v->virtual_local=true;v->fixed_frame=false;s->promoted_locals++;
      }
    }
  }
  for(unsigned n=1;n<c->next_id;n++)if(s->values[n].exported||s->values[n].virtual_local)s->values[n].var=f->nvars++;
  f->vars=calloc(f->nvars?f->nvars:1,sizeof *f->vars); f->varcap=f->nvars;
  if(!f->vars||!f->block)fe_error(s->at,"out of memory");
  for(unsigned n=1;n<c->next_id;n++)if(s->values[n].exported||s->values[n].virtual_local)f->vars[s->values[n].var].type=word(s,s->values[n].type);
  if(c->nparams>UINT_MAX/2-1)fe_error(s->at,"too many parameters");
  s->memret=bymemory(c->result)&&!air_x87_result_slots(c->result.abi);f->sysv_ret_abi=(uint8_t)reg_abi(c->result);
  (void)word(s,c->result);
  size_t cap=c->nparams*2+1;
  f->argc=s->memret;f->param_cap=(unsigned)cap;
  f->param_f64=calloc(cap,1);s->args=calloc(c->nparams?c->nparams:1,sizeof *s->args);
  s->param_slot=calloc(c->nparams?c->nparams:1,sizeof *s->param_slot);
  s->param_abi=calloc(c->nparams?c->nparams:1,sizeof *s->param_abi);
  if(!f->param_f64||!s->args||!s->param_slot||!s->param_abi)fe_error(s->at,"out of memory");
  AirStackArg *mem=NULL;AbiBank bank={.gp=s->memret};
  for(size_t p=0;p<c->nparams;p++){
    CirType t=c->params[p];if(empty_abi(t))continue;
    unsigned abi=alloc_regabi(&bank,t);
    s->param_slot[p]=f->argc;s->param_abi[p]=abi;
    if(abi==AIR_ABI_SSE128){
      f->param_f64[f->argc++]=AIR_ARG_XMM128;
    }else if(abi){
      for(unsigned a=abi;a;a>>=2)if(a&3)f->param_f64[f->argc++]=(a&3)==AIR_ABI_SSE;
    }else{
      if(byref(t)){if(!mem)mem=fe_alloc(cap*sizeof *mem);mem[f->argc]=memory_arg(s,t);}
      f->param_f64[f->argc++]=fp(t);
    }
  }
  f->param_stack=mem;
  f->ret_f64=fp(c->result);f->is_vararg=c->variadic;
}
static void translate(Fn *s) {
  const CirFn *c=s->src;AirFunction *f=&s->f;prepare(s);
  for(unsigned j=1;j<=c->len;j++) {
    unsigned bi=s->blockmap[j];AirBlock *out=&f->block[bi];const CirBlock *b=&c->blocks[j-1];s->cur=j;
    out->start=f->nv;s->at=b->inst[0].loc;s->stored_local=0;
    if(j==1) {
      if(s->memret)s->retbuf=put(s,AIR_ARG,AIR_U64,0,0,0,0);
      /* Capture physical parameter registers before reconstructing any
         aggregate homes. All AIR_ARG instructions precede setters/loads. */
      unsigned words_buf[16];
      unsigned *words=f->argc>16?fe_alloc(f->argc*sizeof *words):words_buf;
      for(size_t p=0;p<c->nparams;p++){
        if(empty_abi(c->params[p]))continue;
        unsigned abi=s->param_abi[p],slot=s->param_slot[p];
        if(abi==AIR_ABI_SSE128){
          s->args[p]=put(s,AIR_ARG,AIR_U64,0,0,0,slot);
        }else if(abi){
          for(unsigned a=abi;a;a>>=2)if(a&3){
            words[slot]=put(s,AIR_ARG,(a&3)==AIR_ABI_SSE?AIR_F64:AIR_U64,0,0,0,slot);slot++;
          }
        }else s->args[p]=put(s,AIR_ARG,word(s,c->params[p]),0,0,0,slot);
      }
      for(size_t p=0;p<c->nparams;p++)if(empty_abi(c->params[p])) {
        s->args[p]=frame(s,1,c->params[p].align);
      }else if(s->param_abi[p]&&s->param_abi[p]!=AIR_ABI_SSE128){
        unsigned abi=s->param_abi[p],slot=s->param_slot[p];
        unsigned home=frame(s,16,8);
        for(unsigned j=0;abi;abi>>=2,j++)if(abi&3){
          unsigned x=words[slot++];
          put(s,AIR_STORE,AIR_U64,byte_offset(s,home,j*8),x,(abi&3)==AIR_ABI_SSE?40:8,0);
        }
        s->args[p]=home;
      }
      if(f->argc>16)free(words);
      if(s->memret && c->len>1){
        f->vars=more(f->vars,&f->varcap,f->nvars+1,sizeof *f->vars);
        unsigned id=f->nvars++;f->vars[id]=(AirVar){AIR_U64,1};
        put(s,AIR_VSET,AIR_U64,s->retbuf,0,0,id);s->retbuf=id;
      }
      if(c->has_alloca){
        f->vars=more(f->vars,&f->varcap,f->nvars+1,sizeof *f->vars);
        s->alloca_floor=f->nvars++;
        f->vars[s->alloca_floor]=(AirVar){AIR_U64,1};
        put(s,AIR_VSET,AIR_U64,rawimm(s,UINT64_MAX),0,0,s->alloca_floor);
      }
    }
    for(size_t k=0;k+1<b->len;k++){
      const CirInst *i=&b->inst[k];s->at=i->loc;
      if(i->op==CIR_PARAM&&j!=1)fe_error(i->loc,"CIR backend: parameter binding must be in entry");
      save(s,i->id,lower(s,i));
    }
    const CirInst *term=&b->inst[b->len-1];s->at=term->loc;out->line=(int)term->loc.line;
    switch(term->op){
    case CIR_JUMP:out->exit=AIR_JMP;out->target=s->blockmap[term->yes];break;
    case CIR_INDIRECT_JUMP:out->exit=AIR_JMPI;out->result=get(s,term->a);break;
    case CIR_SWITCH:{
      const CirSwitch *d=term->dispatch;
      unsigned start=f->nswitch_cases;
      if(d->count>AIR_MAX_VALUES-start||
         !air_switch_reserve(f,f->nswitches+1,start+(unsigned)d->count))
        fe_error(term->loc,"CIR to AIR: cannot allocate switch in %s",c->name);
      out->exit=AIR_SWITCH;out->target=f->nswitches++;out->result=get(s,term->a);
      f->switches[out->target]=(AirSwitch){start,(unsigned)d->count,s->blockmap[d->fallback]};
      for(size_t n=0;n<d->count;n++){
        const CirSwitchCase *cs=d->cases+n;
        f->switch_cases[f->nswitch_cases++]=(AirSwitchCase){cs->key,s->blockmap[cs->target],cs->span};
      }
      break;
    }
    case CIR_BRANCH:{
      bool invert=invert_for_fallthrough(s,term,j+1);
      out->exit=AIR_JNZ;out->target=s->blockmap[invert?term->no:term->yes];
      unsigned cond=get(s,term->a);CirType t=s->values[term->a].type;
      cond=awide(t)?wtruth(s,cond):fp(t)?truth(s,cond,t):cond;
      /* Negate the evaluated truth, not a floating comparison: ordered
         comparisons and their complements differ for NaN. AIR folds an
         integer comparison followed by ZERO directly to inverse flags. */
      out->result=invert?put(s,AIR_ZERO,AIR_U64,cond,0,0,0):cond;
      if(!invert&&term->no!=j+1)
        f->block[bi+1]=(AirBlock){.start=f->nv,.end=f->nv,.exit=AIR_JMP,
          .target=s->blockmap[term->no],.line=(int)s->at.line};
      break;
    }
    case CIR_RETURN:
      out->exit=AIR_RET;out->result=term->a&&!empty_abi(c->result)?get(s,term->a):rawimm(s,0);
      if(f->sysv_ret_abi&&!air_x87_result_slots(f->sysv_ret_abi)){
        unsigned dst=frame(s,16,8);
        out->result=copy_object(s,c->result,dst,out->result);
      }else if(s->memret){
        unsigned dst=s->retbuf;
        if(c->len>1){f->vars[dst].uses++;dst=put(s,AIR_VGET,AIR_U64,0,0,0,dst);}
        out->result=copy_object(s,c->result,dst,out->result);
      }
      break;
    case CIR_UNREACHABLE:out->exit=AIR_TRAP;break;
    default:fe_error(term->loc,"CIR backend: unterminated block");
    }
    out->end=f->nv;
  }
}
static void quoted(FILE *out,const char *sym){
  fputc('"',out);for(const char *p=sym;*p;p++){
    unsigned char c=(unsigned char)*p;if(c<' '||c==127)fe_error((SrcLoc){0},"invalid assembler symbol");
    if(*p=='"'||*p=='\\')fputc('\\',out);
    fputc(*p,out);
  }fputc('"',out);
}
static void byte_run(FILE *out,const uint8_t *p,size_t n) {
  for(size_t j=0;j<n;j++){
    if(!(j%16))fputs("\t.byte ",out);
    fprintf(out,"0x%02x",p[j]);fputc((j%16==15||j+1==n)?'\n':',',out);
  }
}
static int by_site(const void *p,const void *q) {
  const AirReloc *a=p,*b=q;
  if(a->site!=b->site)return (a->site>b->site)-(a->site<b->site);
  /* Zero-byte native labels precede any source bytes at the same offset. */
  if(a->kind==AIR_RELOC_RAW&&b->kind==AIR_RELOC_RAW)return (a->id>b->id)-(a->id<b->id);
  return (b->kind==AIR_RELOC_RAW)-(a->kind==AIR_RELOC_RAW);
}
static void record_cfi(void *ctx,size_t at,int reg,int offset){
  Fn *s=ctx;
  if(at==SIZE_MAX){s->ncfi=0;return;}
  s->cfi=more(s->cfi,&s->cficap,s->ncfi+1,sizeof *s->cfi);
  s->cfi[s->ncfi++]=(Cfi){at,reg,offset};
}
static void record_debug(void *ctx,size_t at,unsigned id){
  Fn *s=ctx;
  if(at==SIZE_MAX){s->ndebug_rows=0;return;}
  if(s->ndebug_rows&&s->debug_rows[s->ndebug_rows-1].id==id)return;
  s->debug_rows=more(s->debug_rows,&s->debug_row_cap,
                     s->ndebug_rows+1,sizeof *s->debug_rows);
  s->debug_rows[s->ndebug_rows++]=(DebugRow){at,id};
}
static size_t debug_file(DebugFiles *d,const char *path){
  for(size_t j=0;j<d->paths.len;j++)
    if(!strcmp(d->paths.data[j],path))return j+1;
  fe_strpush(&d->paths,path);
  fprintf(d->out,"\t.file %zu \"",d->paths.len);
  for(const unsigned char *p=(const unsigned char *)path;*p;++p){
    if(*p<' '||*p==127)fprintf(d->out,"\\%03o",(unsigned)*p);
    else {
      if(*p=='"'||*p=='\\')fputc('\\',d->out);
      fputc(*p,d->out);
    }
  }
  fputs("\"\n",d->out);
  return d->paths.len;
}
static void emit_debug_loc(DebugFiles *d,SrcLoc at){
  if(!d||!at.path||!at.line)return;
  size_t file=debug_file(d,at.path);
  /* AIR writes encoded instructions as .byte/.long, which GAS does not
     treat as instruction boundaries. An explicit view commits at this PC
     rather than deferring until the next .loc after those raw bytes. */
  fprintf(d->out,"\t.loc %zu %u %u view -0\n",file,at.line,at.column);
}
static void emit_marks_until(FILE *out,const Fn *s,const AirMachineCode *code,size_t stop,
                             size_t *used,unsigned *next,unsigned *debug_next){
  static const char *const regs[]={"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
    "r8","r9","r10","r11","r12","r13","r14","r15"};
  while(*next<s->ncfi||*debug_next<s->ndebug_rows){
    size_t a=*next<s->ncfi?s->cfi[*next].at:SIZE_MAX;
    size_t b=*debug_next<s->ndebug_rows?s->debug_rows[*debug_next].at:SIZE_MAX;
    size_t at=a<b?a:b;
    if(at>stop)break;
    if(a<=b){
      if(at<*used)fe_error(s->at,"unwind state overlaps inline assembly or relocation");
      byte_run(out,code->bytes+*used,at-*used);*used=at;
      Cfi row=s->cfi[(*next)++];
      if(row.reg<0)fprintf(out,"\t.cfi_def_cfa %%%s, %d\n",row.reg==-3?"rbp":"rsp",row.reg==-1?8:16);
      else if(row.offset)fprintf(out,"\t.cfi_offset %%%s, %d\n",regs[row.reg],row.offset);
      else fprintf(out,"\t.cfi_restore %%%s\n",regs[row.reg]);
    }else{
      DebugRow row=s->debug_rows[(*debug_next)++];
      if(at<*used||at==code->size)continue;
      byte_run(out,code->bytes+*used,at-*used);*used=at;
      emit_debug_loc(s->debug,s->debug_locs[row.id-1]);
    }
  }
}
#include "cir_air_ms_entry.inc"

static void function_output(FILE *out,Fn *s,AirMachineCode *code,AirRelocs *relocs,size_t serial) {
  const CirFn *c=s->src;Names *symbols=s->symbols;
  fputc('\n',out);
  if(c->section){
    fputs("\t.section ",out);quoted(out,c->section);
    fprintf(out,",\"ax%s\",@progbits\n",cir_retains_section(s->module,c->section)?"R":"");
  }else if(c->retain||s->function_sections){
    size_t n=strlen(c->name)+7;char *name=fe_alloc(n);
    snprintf(name,n,".text.%s",c->name);
    fputs("\t.section ",out);quoted(out,name);
    fputs(c->retain?",\"axR\",@progbits\n":",\"ax\",@progbits\n",out);
  }
  else fputs("\t.text\n",out);
  fprintf(out,"\t.p2align %u\n",s->fn_align);
  if(c->alignment>1)fprintf(out,"\t.balign %u\n",c->alignment);
  if(s->verbose_asm)fprintf(out,"\t# AIR native function: %zu bytes, %zu CIR blocks, %zu ELF relocation(s)\n",
                            code->size,c->len,relocs->count);
  fputs(c->weak?"\t.weak ":c->internal?"\t.local ":"\t.globl ",out);
  quoted(out,c->name);fputc('\n',out);
  cir_emit_symbol_visibility(out,s->module,c->name);
  fputs("\t.type ",out);quoted(out,c->name);fputs(",@function\n",out);quoted(out,c->name);fputs(":\n",out);
  if(c->ms_abi){
    emit_ms_entry(out,c,serial,s->f.x64_cfi!=NULL,!s->f.x64_no_sse);
    fputs("\t.size ",out);quoted(out,c->name);fputs(",.-",out);quoted(out,c->name);fputc('\n',out);
    fprintf(out,"\t.p2align %u\n\t.type .Lair_ms_body_%zu,@function\n.Lair_ms_body_%zu:\n",
            s->fn_align,serial,serial);
  }
  if(relocs->count)qsort(relocs->items,relocs->count,sizeof *relocs->items,by_site);
  size_t used=0;unsigned next_cfi=0,next_debug=0;
  emit_debug_loc(s->debug,c->loc);
  if(s->f.x64_cfi)fputs("\t.cfi_startproc\n",out);
  for(size_t k=0;k<relocs->count;k++){
    AirReloc r=relocs->items[k];
    if(r.site<used||r.site>code->size)fe_error((SrcLoc){0},"CIR backend: relocation outside code");
    emit_marks_until(out,s,code,r.site,&used,&next_cfi,&next_debug);
    byte_run(out,code->bytes+used,r.site-used);
    if(r.kind==AIR_RELOC_RAW){used=r.site+emit_raw_text(out,s,&r,code->bytes,code->size);continue;}
    if(r.id>=symbols->len||code->size-r.site<4)fe_error((SrcLoc){0},"CIR backend: invalid machine relocation");
    bool abs=r.kind==AIR_RELOC_X64_ABS32||r.kind==AIR_RELOC_X64_ABS32S;
    bool tls=r.kind==AIR_RELOC_X64_TLSGD;
    if(!abs&&!tls&&r.kind!=AIR_RELOC_X64_DATA&&r.kind!=AIR_RELOC_X64_SHORT_ADDR&&r.kind!=AIR_RELOC_X64_SHORT_CALL)
      fe_error((SrcLoc){0},"CIR backend: unsupported relocation %u",r.kind);
    const Sym *sym=&symbols->data[r.id];
    if(tls){
      fputs("\t.type ",out);quoted(out,sym->name);fputs(",@tls_object\n",out);
    }
    const char *kind=tls?"R_X86_64_TLSGD":r.kind==AIR_RELOC_X64_ABS32?"R_X86_64_32":
      r.kind==AIR_RELOC_X64_ABS32S?"R_X86_64_32S":
      r.kind==AIR_RELOC_X64_SHORT_CALL?"R_X86_64_PLT32":"R_X86_64_PC32";
    fprintf(out,"\t.reloc ., %s, ",kind);
    if(sym->cell)fprintf(out,".Lair_cir_slot_%u",r.id);else quoted(out,sym->name);
    fprintf(out,"%+lld\n\t.long 0\n",(long long)r.addend-(abs?0:4));used=r.site+4;
  }
  emit_marks_until(out,s,code,code->size,&used,&next_cfi,&next_debug);
  byte_run(out,code->bytes+used,code->size-used);
  if(s->f.x64_cfi)fputs("\t.cfi_endproc\n",out);
  if(c->ms_abi)fprintf(out,"\t.size .Lair_ms_body_%zu,.-.Lair_ms_body_%zu\n",serial,serial);
  else{
    fputs("\t.size ",out);quoted(out,c->name);
    fputs(",.-",out);quoted(out,c->name);fputc('\n',out);
  }
}
/* Start with unambiguous direct integer/pointer SysV edges. Do not select
 * jumps from users of alternate calling conventions, floating return homes,
 * frame introspection, or manual/dynamic stack state. The AIR pass also
 * proves no local address escapes and rejects stack arguments and asm. */
static void c23_sibling_calls(Fn *s){
  AirFunction *f=&s->f;
  if(f->ret_f64||f->extra_frame||f->x64_realign_rsp)return;
  for(size_t j=0;j<s->src->len;++j)
    for(size_t k=0;k<s->src->blocks[j].len;++k)
      if(cir_returns_twice(&s->src->blocks[j].inst[k]))return;
  for(unsigned j=0;j<f->ncalls;++j){
    const AirCall *c=&f->calls[j];
    if(!c->is_short||c->is_vararg||c->ret_f64||c->x64_ms_abi||c->x64_tls_gd)return;
  }
  for(unsigned j=0;j<f->ncall_args;++j)if(f->call_args[j].is_f64)return;
  for(unsigned j=0;j<f->nv;++j){
    AirOp op=f->v[j].op;
    if(op==AIR_STACK_SAVE||op==AIR_STACK_RESTORE||op==AIR_STACK_ALLOC||
       op==AIR_PIN_GET||op==AIR_PIN_SET)return;
  }
  /* CIR integer results are normally extended for internal users. A tail
     jump preserves the external ABI when the same narrow type is returned
     directly: the caller only observes the declared low bits. Try peeling
     just the call's own extension; restore it on every unmarked edge. */
  unsigned *original=fe_alloc(f->nb*sizeof(*original));
  CirType rt=s->src->result;
  if(rt.kind==CIR_INT&&!(rt.flags&CIR_BOOL)&&(rt.bits==8||rt.bits==16||rt.bits==32)){
    for(size_t j=0;j<s->src->len;++j){
      const CirBlock *b=&s->src->blocks[j];
      if(b->len<2)continue;
      const CirInst *term=&b->inst[b->len-1],*call=&b->inst[b->len-2];
      if(term->op!=CIR_RETURN||call->op!=CIR_CALL||term->a!=call->id||
         call->type.kind!=rt.kind||call->type.bits!=rt.bits||call->type.flags!=rt.flags)continue;
      unsigned bi=s->blockmap[j+1];
      unsigned v=f->block[bi].result;
      const AirValue *e=&f->v[v];
      if(e->op!=(uns(rt)?AIR_ZEXT:AIR_SEXT)||f->v[e->a].op!=AIR_CALL)continue;
      original[bi]=v;f->block[bi].result=e->a;
    }
  }
  air_mark_sibling_tail_calls(f);
  for(unsigned j=0;j<f->nb;++j)if(original[j]&&f->v[original[j]].op!=AIR_NOP)
    f->block[j].result=original[j];
  free(original);
}
/* These machine passes operate on compiler-owned virtual slots,
   never C storage. Keep the first use independent of opaque control paths
   and of debug/unwind emission until their individual oracles exist. */
static bool c23_passes_safe(const CirFn *f,const CirOptions *o,bool scoped){
  if(o->code_model==CIR_ABSOLUTE_KERNEL||o->debug_input||o->async_unwind||
     f->variadic||f->has_alloca||f->noipa)return false;
  for(size_t j=0;j<f->len;j++)for(size_t k=0;k<f->blocks[j].len;k++){
    const CirInst *i=&f->blocks[j].inst[k];
    if(cir_returns_twice(i)||(i->type.flags&CIR_ATOMIC))return false;
    /* Scoped C promotion can coexist with unrelated ordinary volatile memory
       operations. Do not relax the checks for any x64 frame or SSA policy. */
    if((i->type.flags&CIR_VOLATILE)&&(!scoped||(i->op!=CIR_LOAD&&i->op!=CIR_STORE)))return false;
    /* prepare still excludes indirect calls from the ordinary entry
       and CFG planners. Only the private dispatch pointer path accepts
       them: a call can mutate the pointee, never the unexposed slot. */
    if(scoped&&i->op==CIR_TLS_ADDR)return false;
    switch(i->op){
    case CIR_ASM:case CIR_LABEL_MARK:case CIR_LABEL_ADDR:case CIR_INDIRECT_JUMP:
    case CIR_ATOMIC_OP:case CIR_FRAME_ADDRESS:case CIR_RETURN_ADDRESS:
    case CIR_GNU_SETJMP:case CIR_GNU_LONGJMP:
    case CIR_STACK_SAVE:case CIR_STACK_RESTORE:case CIR_VLA_ALLOC:case CIR_ALLOCA:
    case CIR_VA_START:case CIR_VA_ARG:case CIR_VA_COPY:case CIR_VA_END:
      return false;
    default:break;
    }
  }
  return true;
}
/* Keep the builtin an opaque, ordinary call so neither code stores nor
   following execution can move across it. COMDAT gives all translation
   units one callable implementation, including address-taken uses. */
static bool clear_cache_symbol(const char *s){return s&&!strcmp(s,CIR_X64_CLEAR_CACHE);}
static bool uses_clear_cache(const CirModule *m){
  for(size_t j=0;j<m->ndata;j++)
    for(size_t n=0;n<m->data[j].nrelocs;n++)
      if(clear_cache_symbol(m->data[j].relocs[n].symbol))return true;
  for(size_t j=0;j<m->len;j++)
    for(size_t b=0;b<m->fns[j]->len;b++)
      for(size_t n=0;n<m->fns[j]->blocks[b].len;n++)
        if(clear_cache_symbol(cir_symbol(&m->fns[j]->blocks[b].inst[n])))return true;
  return false;
}
static void emit_clear_cache(FILE *out){
  fputs("\t.pushsection .text." CIR_X64_CLEAR_CACHE
        ",\"axG\",@progbits," CIR_X64_CLEAR_CACHE ",comdat\n"
        "\t.weak " CIR_X64_CLEAR_CACHE "\n"
        "\t.hidden " CIR_X64_CLEAR_CACHE "\n"
        "\t.type " CIR_X64_CLEAR_CACHE ",@function\n"
        "\t.p2align 4\n"
        CIR_X64_CLEAR_CACHE ":\n",out);
  /* Keep the coalesced helper and its unwind description identical in all TUs. */
  fputs("\t.cfi_startproc\n",out);
  fputs("\tpushq %rbx\n",out);
  fputs("\t.cfi_adjust_cfa_offset 8\n\t.cfi_offset %rbx,-16\n",out);
  /* x86 instruction/data coherence does not require per-line eviction.
     CPUID serializes this core after the stores (Intel SDM 10.1.3). */
  fputs("\txorl %eax,%eax\n\txorl %ecx,%ecx\n\tcpuid\n\tpopq %rbx\n",out);
  fputs("\t.cfi_restore %rbx\n\t.cfi_adjust_cfa_offset -8\n",out);
  fputs("\tret\n",out);
  fputs("\t.cfi_endproc\n",out);
  fputs("\t.size " CIR_X64_CLEAR_CACHE ",.-" CIR_X64_CLEAR_CACHE "\n"
        "\t.popsection\n",out);
}

static void emit_verified_air(FILE *out,const CirModule *m,const CirOptions *options,
                              bool no_source_file_asm){
  AsmPlacement **placement=m->len?fe_alloc(m->len*sizeof(*placement)):NULL;
  bool verify_placement=false;
  bool local_pic=no_source_file_asm&&options&&options->code_model==CIR_PIC;
  for(size_t j=0;j<m->len;j++){
    placement[j]=construct_placement(m->fns[j]);
    verify_placement|=placement[j]&&placement[j]->requires_verification;
    for(size_t k=0;(!verify_placement||local_pic)&&k<m->fns[j]->len;k++)
      for(size_t i=0;(!verify_placement||local_pic)&&i<m->fns[j]->blocks[k].len;i++){
        const CirInst *in=&m->fns[j]->blocks[k].inst[i];
        if(in->op!=CIR_ASM)continue;
        const char *p=in->asm_data->text;
        /* An assembler directive can change binding; plain instructions
           cannot. Fail closed even for a dot in a comment. */
        if(local_pic&&strchr(p,'.'))local_pic=false;
        if(verify_placement)continue;
        verify_placement=strstr(p,".align")||strstr(p,".balign")||strstr(p,".p2align");
        for(size_t j=0;!verify_placement&&j<in->asm_data->nops;j++)
          verify_placement=fe_asm_flag_constraint(in->asm_data->ops[j].constraint);
      }
  }
  FILE *destination=out;
  char *verified_text=NULL;size_t verified_len=0;
  PlacementMark *proof=NULL;
  if(verify_placement){
    out=open_memstream(&verified_text,&verified_len);
    if(!out)fe_error((SrcLoc){0},"cannot buffer assembly for inline placement verification");
  }
  DebugFiles debug_files={.out=out};
  if(options&&options->debug_input)debug_file(&debug_files,options->debug_input);
  cir_emit_data(out,m,options?options->code_model:CIR_PIC,options&&options->data_sections);
  if(uses_clear_cache(m))emit_clear_cache(out);
  Names names={0};
  if(local_pic)index_local_data(&names,m);
  for(size_t j=0;j<m->len;j++) {
    Fn s={.src=m->fns[j],.symbols=&names,.module=m,.fn_align=4,
      .placement=placement[j],.asm_proof=&proof};
    if(options) {
      s.code_model=options->code_model;
      s.function_sections=options->function_sections;
      if(s.src->ms_abi&&(options->kernel_stack8||s.code_model==CIR_ABSOLUTE_KERNEL))
        fe_error(s.src->loc,"ms_abi definitions require standard x86-64 stack alignment");
      if(s.src->ms_abi&&options->no_sse)require_ms_entry_gpr_body(s.src);
      s.forward_local_stores=options->forward_local_stores&&s.code_model!=CIR_ABSOLUTE_KERNEL;
      s.scalar_mem2reg=options->scalar_mem2reg&&c23_passes_safe(s.src,options,false);
      s.scoped_mem2reg=options->scoped_mem2reg&&c23_passes_safe(s.src,options,true);
      s.rematerialize_frame=s.forward_local_stores&&!options->debug_input&&
        !options->async_unwind&&!s.src->variadic&&!s.src->has_alloca&&!s.src->noipa;
      s.prefer_c_fallthrough=options->prefer_c_fallthrough&&s.code_model!=CIR_ABSOLUTE_KERNEL;
      if(options->fn_align_log2)s.fn_align=options->fn_align_log2-1;
      s.verbose_asm=options->verbose_asm;
      if(options->debug_input){
        s.debug=&debug_files;s.f.x64_debug=record_debug;s.f.x64_debug_context=&s;
      }
      if(options->async_unwind){s.f.x64_cfi=record_cfi;s.f.x64_cfi_context=&s;}
      s.f.x64_no_sse=options->no_sse;s.f.x64_no_x87=options->no_x87;
      s.f.x64_realign_rsp=options->kernel_stack8;
      s.f.x64_skip_rax_setup=options->skip_rax_setup;
      s.f.is_aot=options->schedule!=CIR_SCHEDULE_FAST;
      if(options->schedule==CIR_SCHEDULE_FULL)s.f.x64_opt_flags|=AIR_X64_OPT_NO_EGRAPH;
      /* Reserve a word to keep RBP materialized even for a trivial leaf. */
      if(options->frame_pointer)s.f.extra_frame=8;
    }
    translate(&s);
    if(s.src->ms_abi&&s.f.x64_no_sse)require_ms_entry_gpr_lowering(&s);
    /* Keep unwind-bearing functions as ordinary calls until the combined
       tail-edge and unwind transitions have an independent runtime oracle. */
    if(options&&options->sibling_calls&&!options->async_unwind&&!s.src->ms_abi)c23_sibling_calls(&s);
    if(options && options->warn_frame_gt && (unsigned)s.f.frame_size>options->warn_frame_gt)
      fe_warn(s.src->blocks[0].inst[0].loc,"local frame for %s is at least %d bytes (limit %u)",
              s.src->name,s.f.frame_size,options->warn_frame_gt);
    if(s.verbose_asm&&s.scoped_mem2reg)
      fprintf(out,"\t# AIR scoped C mem2reg %s: locals=%u\n",s.src->name,s.promoted_locals);
    AirX64OptStats shared_stats={0};
    if(options&&(options->shared_ssa||options->shared_licm)&&s.f.nvars&&
       c23_passes_safe(s.src,options,false)){
      /* -O1 limits the shared dataflow solve to small generated leaves.
         A call or an over-budget function still gets normal local optimization. */
      if(options->shared_ssa&&(!options->leaf_ssa||
         (!s.f.ncalls&&s.f.nb<=12&&s.f.nv<=192&&s.f.nvars<=24)))
        s.f.x64_opt_flags|=AIR_X64_OPT_VIRTUAL_SSA;
      if(options->shared_licm&&!s.f.nswitches) {
        if(s.promoted_locals&&s.f.ncalls&&!s.scoped_mem2reg)
          s.f.x64_opt_flags|=AIR_X64_OPT_PRIVATE_SCALE_LICM;
        else if(!s.f.ncalls)
          s.f.x64_opt_flags|=AIR_X64_OPT_VIRTUAL_LICM;
      }
      if(s.verbose_asm&&s.f.x64_opt_flags)s.f.x64_opt_stats=&shared_stats;
    }
    AirMachineCode code={0};AirRelocs rel={0};AirCompileError err={0};
    if(!air_compile_detailed(AIR_TARGET_X64_SYSV,&s.f,&code,&rel,&err)){
      SrcLoc l=s.at;if(err.line)l.line=err.line;
      fe_error(l,"CIR to AIR: %s: %s",s.src->name,err.message?err.message:"backend failure");
    }
    if(s.f.x64_opt_stats){
      if(s.f.x64_opt_flags&AIR_X64_OPT_VIRTUAL_SSA)
        fprintf(out,"\t# AIR SSA %s: slots=%u folds=%u dead=%u\n",
                s.src->name,shared_stats.ssa_slots,shared_stats.ssa_folds,shared_stats.ssa_dead);
      if(s.f.x64_opt_flags&(AIR_X64_OPT_VIRTUAL_LICM|AIR_X64_OPT_PRIVATE_SCALE_LICM))
        fprintf(out,"\t# AIR LICM %s: hoists=%u\n",s.src->name,shared_stats.licm_hoists);
    }
    function_output(out,&s,&code,&rel,j);air_machine_code_dispose(&code);air_relocs_dispose(&rel);
    free(s.f.v);free(s.f.block);free(s.f.vars);free(s.f.calls);free(s.f.call_args);free(s.f.param_f64);free((void *)s.f.param_stack);
    free(s.f.switches);free(s.f.switch_cases);
    free(s.debug_locs);free(s.debug_rows);
    free(s.cfi);free(s.values);free(s.blockmap);free(s.args);free(s.param_slot);free(s.param_abi);free(s.raw_text);free(s.f.asms);
  }
  for(unsigned i=0;i<names.len;i++)cir_emit_symbol_visibility(out,m,names.data[i].name);
  for(unsigned i=0;i<names.len;i++)if(names.data[i].cell) {
    if(options&&options->data_sections)
      fprintf(out,"\t.section .data.rel.ro.local.air.%u,\"aw\",@progbits\n",i);
    else fputs("\t.section .data.rel.ro.local,\"aw\",@progbits\n",out);
    fprintf(out,"\t.p2align 3\n.Lair_cir_slot_%u:\n\t.quad ",i);
    quoted(out,names.data[i].name);fputc('\n',out);
  }
  cir_emit_links(out,m);
  fputs("\t.section .note.GNU-stack,\"\",@progbits\n",out);free(names.local_data);free(names.slots);free(names.data);free(debug_files.paths.data);
  if(verify_placement){
    if(fclose(out))fe_error((SrcLoc){0},"cannot finish assembly placement stream");
    if(proof)verify_placement_stream(verified_text,verified_len,proof);
    if(fwrite(verified_text,1,verified_len,destination)!=verified_len)
      fe_error((SrcLoc){0},"cannot write verified assembly");
    free(verified_text);
  }else if(proof)fe_error(proof->loc,"inline assembler placement was not staged for verification");
}

void cir_emit_air(FILE *out,const CirModule *m,const CirOptions *options){
  cir_verify(m);
  /* Direct callers did not pass through the raw translator. In particular,
     we cannot distinguish user file asm from generated x87 helpers here. */
  emit_verified_air(out,m,options,false);
}

FILE *cir_compile_air(CirModule *m,const CirOptions *options,const char *path){
  cir_verify(m);
  if(options->no_x87)for(size_t f=0;f<m->len;f++){
    CirFn *fn=m->fns[f];
    if(fn->result.kind==CIR_FLOAT&&fn->result.bits==80)
      fe_error((SrcLoc){0},"x87 return disabled for %s",fn->name);
    for(size_t p=0;p<fn->nparams;p++)if(fn->params[p].kind==CIR_FLOAT&&fn->params[p].bits==80)
      fe_error((SrcLoc){0},"x87 argument disabled for %s",fn->name);
    for(size_t b=0;b<fn->len;b++)for(size_t j=0;j<fn->blocks[b].len;j++){
      const CirInst *i=&fn->blocks[b].inst[j];
      if(i->type.kind==CIR_FLOAT&&i->type.bits==80)
        fe_error(i->loc,"x87 operation requires a disabled register file");
      const CirType *at=cir_arg_types(i);
      if(at)for(size_t n=0;n<cir_nargs(i);n++)if(at[n].kind==CIR_FLOAT&&at[n].bits==80)
        fe_error(i->loc,"x87 argument requires a disabled register file");
    }
  }
  /* Capture the raw module's assembler presence before x87 adds trusted
     helper text. Do not expose this attestation in the direct API. */
  bool no_source_file_asm=!m->file_asm.len;
  bool rewritten=cir_lower_x87(m);
  FILE *out=fe_open_output(path);
  /* A no-op legalization leaves the verified input unchanged. Check the
     module again only when it was rewritten, after opening output just
     as in the direct emitter path used before. */
  if(rewritten)cir_verify(m);
  emit_verified_air(out,m,options,no_source_file_asm);
  return out;
}
