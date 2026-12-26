#include "cir_full_artifact.h"
#include "air/sort.h"
#include <stdlib.h>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

/* Filename/debug attribution is intentionally not an ABI feature. The driver
 * must reject debug/instrumented builds before creating this profile. */
enum { N_FN=4096, N_DATA=4096, N_OP=8192, N_ARG=32, N_RELOC=16384,
       N_SYM=512, N_BLOCK=256, N_COPY=128, DATA_SIZE=1024*1024, N_ARENA=64*1024*1024 };
typedef struct Slab { struct Slab *next;size_t used,cap;max_align_t pad;unsigned char data[]; } Slab;
typedef struct { bool writing;const unsigned char *input;unsigned char *buf;size_t n,cap;unsigned version;
  const char *error,*function;char detail[768];Slab *slabs;size_t allocated; } IO;
static void bad(IO *s,const char *why){
  if(s->error)return;
  if(s->function){
    snprintf(s->detail,sizeof s->detail,"%s in function '%s'",why,s->function);
    s->error=s->detail;
  }else s->error=why;
}
static const char *diagnostic(const IO *s){
  /* The caller can report a contextual failure without owning heap memory. */
  static _Thread_local char result[sizeof s->detail];
  if(s->error!=s->detail)return s->error;
  memcpy(result,s->detail,sizeof result);return result;
}
static void releaseslabs(Slab *p){while(p){Slab *next=p->next;free(p);p=next;}}
static void *take(IO *s,size_t count,size_t width){
  if(!count||s->error)return NULL;
  const size_t a=_Alignof(max_align_t);
  if(count>(N_ARENA-a)/width){bad(s,"full CIR artifact decoded allocation limit");return NULL;}
  size_t need=(count*width+a-1)/a*a;Slab *p=s->slabs;
  if(!p||need>p->cap-p->used){
    size_t cap=need<16384?16384:need;
    if(cap+sizeof *p>N_ARENA-s->allocated){bad(s,"full CIR artifact decoded allocation limit");return NULL;}
    p=calloc(1,sizeof *p+cap);if(!p){bad(s,"out of memory decoding full CIR artifact");return NULL;}
    p->cap=cap;p->next=s->slabs;s->slabs=p;s->allocated+=sizeof *p+cap;
  }
  void *q=p->data+p->used;p->used+=need;return q;
}
static const unsigned char *span(IO *s,const void *src,size_t n){
  if(s->error)return NULL;
  if(s->writing){
    if(n>CIR_FULL_ARTIFACT_MAX-s->n){bad(s,"full CIR artifact exceeds byte limit");return NULL;}
    if(s->n+n>s->cap){
      size_t cap=s->cap?s->cap*2:1024;if(cap<s->n+n)cap=s->n+n;
      if(cap>CIR_FULL_ARTIFACT_MAX)cap=CIR_FULL_ARTIFACT_MAX;
      void *p=realloc(s->buf,cap);if(!p){bad(s,"out of memory writing full CIR artifact");return NULL;}
      s->buf=p;s->cap=cap;
    }
    if(n)memcpy(s->buf+s->n,src,n);
    s->n+=n;return src;
  }
  if(n>s->cap-s->n){bad(s,"truncated full CIR artifact");return NULL;}
  const unsigned char *p=s->input+s->n;s->n+=n;return p;
}
static uint64_t word(IO *s,uint64_t v,unsigned w){
  unsigned char tmp[8];for(unsigned j=0;j<w;j++)tmp[j]=(unsigned char)(v>>(j*8));
  const unsigned char *p=span(s,tmp,w);if(!p)return 0;
  uint64_t r=0;for(unsigned j=0;j<w;j++)r|=(uint64_t)p[j]<<(j*8);return r;
}
static size_t number(IO *s,size_t v,size_t lim,const char *what){
  size_t z=s->writing?v:(size_t)word(s,0,4);
  if(z>lim){
    char msg[160];snprintf(msg,sizeof msg,"full CIR %s %zu exceeds profile limit %zu",what,z,lim);
    if(!s->function&&!s->error){
      snprintf(s->detail,sizeof s->detail,"%s",msg);s->error=s->detail;
    }else bad(s,msg);
    return 0;
  }
  if(s->writing)word(s,z,4);
  return z;
}
static const char *symbol(IO *s,const char *name,bool optional){
  size_t n=number(s,s->writing&&name?strlen(name):0,N_SYM,"symbol length");if(s->error)return NULL;
  if(!n){if(!optional)bad(s,"empty full CIR symbol");return NULL;}
  const unsigned char *b=span(s,name,n);if(!b)return NULL;
  for(size_t j=0;j<n;j++){
    unsigned c=b[j];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||
             (j&&c>='0'&&c<='9')||c=='_'||c=='.'||c=='$')){
      bad(s,"unsupported full CIR ELF symbol spelling");return NULL;}
  }
  if(s->writing)return name;
  char *result=take(s,n+1,1);if(result)memcpy(result,b,n);return result;
}
static bool pow2(size_t n){return n&&!(n&(n-1));}
static CirType type(IO *s,CirType t){
  /* Fixed wire kind numbers, independent of CirKind. */
  unsigned k=s->writing?(t.kind==CIR_VOID?0:t.kind==CIR_INT?1:t.kind==CIR_PTR?2:255):0;
  k=(unsigned)word(s,k,1);
  if(s->writing&&(t.abi||t.bits>255||t.align>255||t.size>255))bad(s,"unsupported full CIR scalar ABI");
  t.kind=k==0?CIR_VOID:k==1?CIR_INT:CIR_PTR;t.abi=0;
  t.bits=(unsigned)word(s,t.bits,1);t.size=(unsigned)word(s,t.size,1);t.align=(unsigned)word(s,t.align,1);
  t.flags=(unsigned char)word(s,t.flags,1);
  if(k>2||(t.flags&~(CIR_UNSIGNED|CIR_VOLATILE|CIR_BOOL))||
     (k==0&&(t.flags||t.bits||t.size||t.align>1))||
     (k==1&&(!(t.size==1||t.size==2||t.size==4||t.size==8)||t.align!=t.size||
           !(t.bits==8*t.size||(t.bits==1&&t.size==1&&(t.flags&CIR_BOOL)))))||
     ((t.flags&CIR_BOOL)&&(k!=1||t.size!=1))||
     (k==2&&(t.bits!=64||t.size!=8||t.align!=8||(t.flags&CIR_BOOL))))
    bad(s,"invalid or unsupported full CIR scalar type");
  return t;
}
/* An aggregate is admitted only as a memory-copy descriptor, not as
 * a value, argument or result. Preserve its layout/ABI metadata even
 * though the backend uses only its size for this operation. */
static CirType copy_type(IO *s,CirType t){
  if(s->writing&&(t.kind!=CIR_AGG||t.size>N_COPY||t.bits!=8*t.size||t.align>16))
    bad(s,"unsupported full CIR aggregate copy layout");
  t.kind=CIR_AGG;
  t.size=(unsigned)word(s,t.size,1);t.bits=8*t.size;t.align=(unsigned)word(s,t.align,1);
  t.flags=(uint8_t)word(s,t.flags,1);t.abi=(uint8_t)word(s,t.abi,1);
  bool valid_abi=t.abi==CIR_ABI_SSE128?t.size==16:
    ((t.abi&3)<=2&&(t.abi>>2)<=(t.size>8?2:0));
  bool memory=(t.flags&CIR_BY_MEMORY)!=0;
  if(!t.size||t.size>N_COPY||!pow2(t.align)||t.align>16||t.size%t.align||
     (t.flags&~CIR_BY_MEMORY)||!valid_abi||(t.abi&&memory)||(!memory&&t.size>16))
    bad(s,"invalid or unsupported full CIR aggregate copy layout");
  return t;
}
static bool same(CirType a,CirType b){return a.kind==b.kind&&a.bits==b.bits&&a.size==b.size&&
  a.align==b.align&&a.flags==b.flags;}
/* Stable legacy artifact opcode whitelist. Native-only CIR_PREFETCH is not
 * included: the writer rejects it and the reader rejects unknown wire tags. */
static const unsigned char ops[]={CIR_PARAM,CIR_CONST,CIR_LOCAL,CIR_SYMBOL,CIR_LOAD,CIR_STORE,CIR_CAST,
  CIR_ADD,CIR_SUB,CIR_MUL,CIR_DIV,CIR_MOD,CIR_SHL,CIR_SHR,CIR_AND,CIR_OR,CIR_XOR,CIR_NEG,CIR_BNOT,
  CIR_EQ,CIR_NE,CIR_LT,CIR_LE,CIR_GT,CIR_GE,CIR_PTRADD,CIR_CALL,CIR_RETURN,
  CIR_JUMP,CIR_BRANCH,CIR_UNREACHABLE,CIR_COPY};
enum { V1_OPS=28, V2_OPS=31 };
static bool valid_sig(unsigned sig,CirType ret,const CirType *p,size_t n){
  if(!sig)return true;
  if(n>4)return false;
  for(size_t j=0;j<=n;j++,sig>>=3){
    CirType t=j?p[j-1]:ret;unsigned x=sig&7;
    if(x<1||x>7)return false;
    /* One coarse aggregate code (7, the only free code); the inliner
     * compares exact types. */
    if(t.kind==CIR_AGG){
      if(x!=7||!t.size||t.size>16)return false;
      continue;
    }
    if(x==7)return false;
    /* A pointer is carried as the u64 word class. */
    if(t.kind==CIR_PTR){
      if(x!=4||t.bits!=64||t.size!=8||t.align!=8||t.flags||t.abi)return false;
      continue;
    }
    if(t.kind!=CIR_INT||t.bits!=(x<=2?32u:64u)||
       t.flags!=((x&1)?0:CIR_UNSIGNED))return false;
  }
  return !sig;
}
static bool edge(CirOp op){return op==CIR_JUMP||op==CIR_BRANCH;}
static bool exit_op(CirOp op){return edge(op)||op==CIR_RETURN||op==CIR_UNREACHABLE;}
static void operands(IO *s,const CirInst *i,const CirFn *f,const CirType *val){
  CirType a=val[i->a],b=val[i->b],t=i->type;bool result=i->id!=0;
  switch(i->op){
    case CIR_LOAD:case CIR_STORE:
      /* Aggregate values are the address of their storage (see cir.h), so
       * they are valid address operands alongside ordinary pointers. */
      if(!i->a||(a.kind!=CIR_PTR&&a.kind!=CIR_AGG)||t.kind==CIR_VOID||
         (i->op==CIR_LOAD?!!i->b:(!i->b||b.kind!=t.kind||b.size!=t.size)))
        bad(s,"invalid full CIR memory operands");
      break;
    case CIR_COPY:
      if(!i->a||!i->b||(a.kind!=CIR_PTR&&a.kind!=CIR_AGG)||
         (b.kind!=CIR_PTR&&b.kind!=CIR_AGG))
        bad(s,"invalid full CIR aggregate copy operands");
      break;
    case CIR_RETURN:
      if(i->b||t.kind!=CIR_VOID||!!i->a!=(f->result.kind!=CIR_VOID)||
         (i->a&&(a.kind!=f->result.kind||a.size!=f->result.size)))
        bad(s,"invalid full CIR return operand");
      break;
    case CIR_CALL:
      if(!i->sym&&(!i->a||a.kind!=CIR_PTR))bad(s,"invalid full CIR indirect callee type");
      for(size_t j=0;j<cir_nargs(i);j++)if(!same(cir_arg_types(i)[j],val[cir_arg(i,j)]))
        bad(s,"invalid full CIR call argument type");
      break;
    case CIR_CAST:case CIR_NEG:case CIR_BNOT:
      if(!i->a||i->b||!result||(i->op!=CIR_CAST&&(t.kind!=CIR_INT||a.kind!=CIR_INT)))
        bad(s,"invalid full CIR unary operands");
      break;
    case CIR_ADD:case CIR_SUB:case CIR_MUL:case CIR_DIV:case CIR_MOD:case CIR_SHL:
    case CIR_SHR:case CIR_AND:case CIR_OR:case CIR_XOR:case CIR_EQ:case CIR_NE:
    case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:case CIR_PTRADD:
      if(!i->a||!i->b||!result||
         (i->op==CIR_PTRADD?(t.kind!=CIR_PTR||a.kind!=CIR_PTR||b.kind!=CIR_INT):
          (t.kind!=CIR_INT||a.kind!=b.kind||
           (a.kind!=CIR_INT&&!(i->op>=CIR_EQ&&i->op<=CIR_GE)))))
        bad(s,"invalid full CIR binary operands");
      break;
    case CIR_BRANCH:
      if(!i->a||(a.kind!=CIR_INT&&a.kind!=CIR_PTR))bad(s,"invalid full CIR branch condition");
      break;
    default:break;
  }
}
static CirInst insn(IO *s,CirInst i,const CirFn *f,const CirType *val,unsigned *next,bool last){
  unsigned tag=0,limit=s->version==1?V1_OPS:s->version==2?V2_OPS:sizeof ops;
  if(s->writing){
    while(tag<limit&&ops[tag]!=i.op)tag++;
    if(tag==limit)bad(s,"unsupported full CIR opcode");
  }
  tag=(unsigned)word(s,tag,1);if(tag>=limit){bad(s,"unknown full CIR opcode");return i;}
  i.op=ops[tag];i.loc=(SrcLoc){.path="<full-lto-object>"};
  i.type=i.op==CIR_COPY?copy_type(s,i.type):type(s,i.type);
  i.id=(unsigned)number(s,i.id,N_OP,"result ID");i.a=(unsigned)number(s,i.a,N_OP,"operand ID");i.b=(unsigned)number(s,i.b,N_OP,"operand ID");
  if(s->error)return i;
  unsigned previous=next?*next:f->next_id;
  if(i.a>=previous||i.b>=previous){bad(s,"full CIR operand out of bounds");return i;}
  bool term=exit_op(i.op),result=i.op!=CIR_STORE&&i.op!=CIR_COPY&&!term&&i.type.kind!=CIR_VOID;
  if((result&&(!i.id||(next?i.id!=previous:i.id>=previous)))||
     (!result&&i.id)||last!=term||(term&&i.type.kind!=CIR_VOID)){
    bad(s,"invalid full CIR result ID or terminator");return i;
  }
  if(result&&next)(*next)++;
  if(i.op!=CIR_CALL&&(i.call_flags||i.subop||i.lto_sig_hi))bad(s,"unexpected full CIR instruction flags");
  switch(i.op){
    case CIR_PARAM:
      i.imm=word(s,i.imm,4);
      if(i.a||i.b||i.imm>=f->nparams||!same(i.type,f->params[i.imm]))bad(s,"invalid full CIR argument binding");
      break;
    case CIR_CONST:
      i.imm=word(s,i.imm,8);
      if(i.a||i.b||!result)bad(s,"invalid full CIR constant");
      break;
    case CIR_LOCAL:
      i.imm=word(s,i.imm,8);i.hi=word(s,i.hi,8);
      if(i.a||i.b||i.type.kind!=CIR_PTR||!i.imm||i.imm>65536||!pow2(i.hi)||i.hi>16)
        bad(s,"unsupported full CIR local allocation");
      break;
    case CIR_SYMBOL:
      i.sym=symbol(s,i.sym,false);i.sym_imm=word(s,i.sym_imm,8);
      if(i.type.kind!=CIR_PTR||i.a||i.b)bad(s,"invalid full CIR symbol address");
      break;
    case CIR_CALL:{
      if(s->writing&&i.call&&i.call->contracted_expression){
        bad(s,"native contracted expression cannot be serialized as a CIR call");break;
      }
      i.sym=symbol(s,i.sym,s->version>=3);
      unsigned flags=(unsigned)word(s,i.call_flags,1),sig=(unsigned)word(s,(unsigned)i.subop|(i.lto_sig_hi<<8),2);
      if(s->error)break;
      if(flags&CIR_CALL_VARIADIC){bad(s,"unsupported full CIR variadic call ABI");break;}
      if(flags&CIR_CALL_MS_ABI){bad(s,"unsupported full CIR Microsoft x64 call ABI");break;}
      if(flags&CIR_CALL_RETURNS_TWICE){bad(s,"unsupported full CIR returns-twice call");break;}
      if(!!i.sym==!!i.a||i.b){bad(s,"invalid full CIR direct/indirect call operands");break;}
      if((!i.sym&&(flags||sig))||
         (flags!=0&&flags!=CIR_CALL_PRIVATE_DIRECT&&flags!=CIR_CALL_LTO_CANDIDATE)||
         !!sig!=(flags==CIR_CALL_LTO_CANDIDATE)){bad(s,"invalid full CIR call metadata");break;}
      i.call_flags=(uint8_t)flags;i.subop=(uint8_t)sig;i.lto_sig_hi=(uint8_t)(sig>>8);
      size_t n=number(s,s->writing?cir_nargs(&i):0,N_ARG,"call argument count");
      if(s->writing&&(cir_nfixed(&i)||(n&&!cir_arg_types(&i)))){bad(s,"unsupported full CIR call argument metadata");break;}
      const CirCall *old=s->writing?i.call:NULL;CirCall *c=NULL;
      if(!s->writing&&n){c=take(s,1,sizeof *c);if(!c)return i;
        c->args=take(s,n,sizeof *c->args);c->arg_types=take(s,n,sizeof *c->arg_types);c->nargs=(unsigned)n;}
      for(size_t j=0;j<n&&!s->error;j++){
        unsigned a=(unsigned)number(s,old?old->args[j]:0,N_OP,"call argument ID");
        CirType t=type(s,old?old->arg_types[j]:(CirType){0});
        if(!a||a>=previous)bad(s,"invalid full CIR call argument");
        if(c&&!s->error){c->args[j]=a;c->arg_types[j]=t;}
      }
      if(!s->writing)i.call=c;
      if(!s->error&&!valid_sig(sig,i.type,cir_arg_types(&i),n))bad(s,"invalid full CIR checked call signature");
      break;
    }
    case CIR_BRANCH:case CIR_JUMP:
      i.yes=(CirId)number(s,i.yes,f->len,"true branch target");
      if(i.op==CIR_BRANCH)i.no=(CirId)number(s,i.no,f->len,"false branch target");
      /* Entry is the parameter-binding/prologue block, not a jump target. */
      if(i.yes<2||(i.op==CIR_BRANCH?(i.no<2||!i.a):!!i.a)||i.b)
        bad(s,"invalid full CIR branch target or operand");
      break;
    case CIR_UNREACHABLE:
      if(i.a||i.b)bad(s,"invalid full CIR unreachable operands");
      break;
    default:break;
  }
  if(val&&!s->error)operands(s,&i,f,val);
  return i;
}
#include "cir_full_cfg.inc"
static void function(IO *s,CirFn *f){
  if(s->writing&&((s->version==1&&f->len!=1)||f->weak||f->ms_abi||f->variadic||f->section||
     f->gnu_setjmp||f->x64_isa||f->has_alloca))bad(s,"unsupported full CIR function linkage or ABI");
  if(s->error)return;
  f->name=symbol(s,f->name,false);s->function=f->name;f->result=type(s,f->result);f->loc=(SrcLoc){.path="<full-lto-object>"};
  unsigned flags=(f->internal?1:0)|(f->retain?2:0)|(f->maybe_unused_private?4:0)|
    (f->private_unplaced?8:0)|(f->noipa?16:0);
  flags=(unsigned)word(s,flags,1);if(flags&~31u)bad(s,"unknown full CIR function flags");
  f->internal=flags&1;f->retain=flags&2;f->maybe_unused_private=flags&4;f->private_unplaced=flags&8;f->noipa=flags&16;
  f->alignment=(unsigned)number(s,f->alignment,4096,"function alignment");if(f->alignment&&!pow2(f->alignment))bad(s,"invalid full CIR function alignment");
  f->lto_sig=(uint16_t)word(s,f->lto_sig,2);f->nparams=number(s,f->nparams,N_ARG,"parameter count");
  if(!s->writing)f->params=take(s,f->nparams,sizeof *f->params);
  for(size_t p=0;p<f->nparams&&!s->error;p++){
    CirType t=type(s,s->writing?f->params[p]:(CirType){0});
    if(t.kind==CIR_VOID)bad(s,"void full CIR argument");
    if(!s->writing)f->params[p]=t;
  }
  if(s->error)return;
  if(!valid_sig(f->lto_sig,f->result,f->params,f->nparams)||
     (f->lto_sig&&(f->internal||f->noipa)))bad(s,"invalid full CIR function signature");
  if(s->version>=2){function_cfg(s,f);return;}
  size_t len=number(s,s->writing?f->blocks[0].len:0,N_OP,"instruction count");
  if(!len){bad(s,"empty full CIR function");return;}
  if(!s->writing){f->len=f->cap=1;f->blocks=take(s,1,sizeof *f->blocks);if(s->error)return;
    f->blocks->len=f->blocks->cap=len;f->blocks->inst=take(s,len,sizeof *f->blocks->inst);}
  if(s->error)return;
  CirType *val=calloc(len+1,sizeof *val);if(!val){bad(s,"cannot allocate full CIR validation table");return;}
  unsigned next=1;size_t frame=0;
  for(size_t j=0;j<len&&!s->error;j++){
    CirInst i=insn(s,s->writing?f->blocks[0].inst[j]:(CirInst){0},f,val,&next,j+1==len);
    if(s->error)break;
    if(i.op==CIR_LOCAL){frame+=(size_t)i.imm+16;if(frame>1024*1024)bad(s,"full CIR local frame exceeds profile");}
    if(i.id)val[i.id]=i.type;
    if(!s->writing)f->blocks[0].inst[j]=i;
  }
  free(val);
  if(s->writing&&next!=f->next_id)bad(s,"non-dense full CIR v1 value IDs");
  f->next_id=next;
}
static void data(IO *s,CirData *d){
  if(s->writing&&(d->weak||d->tls||d->section)){bad(s,"unsupported full CIR data linkage");return;}
  d->name=symbol(s,d->name,false);d->size=number(s,d->size,DATA_SIZE,"data object size");d->align=number(s,d->align,4096,"data alignment");
  if(!pow2(d->align))bad(s,"invalid full CIR data alignment");
  unsigned fl=(d->internal?1:0)|(d->readonly?2:0)|(d->retain?4:0)|(d->bytes?8:0);
  fl=(unsigned)word(s,fl,1);if(fl&~15u)bad(s,"unknown full CIR data flags");
  d->internal=fl&1;d->readonly=fl&2;d->retain=fl&4;
  if(fl&8){
    const unsigned char *p=span(s,d->bytes,d->size);
    if(!s->writing&&!s->error){
      unsigned char *image=take(s,d->size?d->size:1,1);
      if(!s->error){if(d->size)memcpy(image,p,d->size);d->bytes=image;}
    }
  }
  d->nrelocs=number(s,d->nrelocs,N_RELOC,"relocation count");CirReloc *rel=NULL;
  if(!s->writing)d->relocs=rel=take(s,d->nrelocs,sizeof *rel);
  size_t end=0;
  for(size_t j=0;j<d->nrelocs&&!s->error;j++){
    CirReloc r=s->writing?d->relocs[j]:(CirReloc){0};
    r.offset=number(s,r.offset,d->size,"relocation offset");r.width=(unsigned)word(s,r.width,1);
    if(!pow2(r.width)||r.width>8||r.offset<end||r.width>d->size-r.offset){bad(s,"invalid full CIR relocation range");break;}
    end=r.offset+r.width;r.symbol=symbol(s,r.symbol,false);r.subtract=symbol(s,r.subtract,true);
    /* Preserve signed values without converting an out-of-range unsigned
     * integer to int64_t (implementation-defined before C23). */
    uint64_t bits=word(s,(uint64_t)r.addend,8);
    r.addend=(bits>>63)?-1-(int64_t)(UINT64_MAX-bits):(int64_t)bits;
    if(rel)rel[j]=r;
  }
}
static void module(IO *s,CirModule *m){
  static const unsigned char magic[8]={'A','I','R','C','F','U','L','L'};
  const unsigned char *h=span(s,magic,sizeof magic);
  if(!h||memcmp(h,magic,sizeof magic)){bad(s,"bad full CIR artifact magic");return;}
  /* Version, CPU/ELF ABI, language data model and data byte order are
   * independent fields. Never guess a target from the host or section name. */
  s->version=(unsigned)word(s,s->version,2);
  unsigned cpu=(unsigned)word(s,62,2),abi=(unsigned)word(s,1,1);
  unsigned ptr=(unsigned)word(s,8,1),lng=(unsigned)word(s,8,1),endian=(unsigned)word(s,1,1);
  if((s->version<1||s->version>3)||cpu!=62||abi!=1||ptr!=8||lng!=8||endian!=1){bad(s,"unsupported full CIR artifact version, target or ABI");return;}
  if(s->writing&&(m->kernel_image||m->conserve_stack||m->file_asm.len||!m->lto)){
    bad(s,"unsupported full CIR module mode or file assembly");return;
  }
  unsigned flags=(m->prune_orphan_statics?1:0)|(m->optimize_switches?2:0)|(m->inline_small?4:0)|
     (m->unroll_loops?8:0)|(m->peel_loops?16:0)|(m->trace_tails?32:0);
  flags=(unsigned)word(s,flags,4);if(flags&~63u)bad(s,"unknown full CIR module lowering flags");
  m->prune_orphan_statics=flags&1;m->optimize_switches=flags&2;m->inline_small=flags&4;
  m->unroll_loops=flags&8;m->peel_loops=flags&16;m->trace_tails=flags&32;m->lto=true;
  unsigned bo=(unsigned)word(s,m->constant_byte_order==CIR_BYTES_LITTLE?1:m->constant_byte_order==CIR_BYTES_UNKNOWN?0:255,1);
  if(bo>1)bad(s,"unsupported full CIR constant byte order");
  m->constant_byte_order=bo?CIR_BYTES_LITTLE:CIR_BYTES_UNKNOWN;
  m->len=number(s,m->len,N_FN,"function count");m->ndata=number(s,m->ndata,N_DATA,"data object count");
  m->nlinks=number(s,m->nlinks,N_DATA,"alias count");m->nvisibility=number(s,m->nvisibility,N_DATA,"visibility count");
  if(!s->writing){
    m->cap=m->len;m->fns=take(s,m->len,sizeof *m->fns);
    m->datacap=m->ndata;m->data=take(s,m->ndata,sizeof *m->data);
    m->linkcap=m->nlinks;m->links=take(s,m->nlinks,sizeof *m->links);
    m->visibilitycap=m->nvisibility;m->visibility=take(s,m->nvisibility,sizeof *m->visibility);
  }
  for(size_t j=0;j<m->len&&!s->error;j++){
    CirFn f=s->writing?*m->fns[j]:(CirFn){0};
    s->function=f.name;function(s,&f);s->function=NULL;
    if(!s->writing&&!s->error){m->fns[j]=take(s,1,sizeof f);if(!s->error)*m->fns[j]=f;}
  }
  size_t total_data=0;
  for(size_t j=0;j<m->ndata&&!s->error;j++){
    CirData d=s->writing?m->data[j]:(CirData){0};data(s,&d);
    total_data+=d.size;if(total_data>32u*1024u*1024u)bad(s,"full CIR aggregate data bytes exceed limit");
    if(!s->writing)m->data[j]=d;
  }
  for(size_t j=0;j<m->nlinks&&!s->error;j++){
    CirLink l=s->writing?m->links[j]:(CirLink){0};
    if(s->writing&&l.weak)bad(s,"unsupported full CIR weak alias");
    l.name=symbol(s,l.name,false);l.target=symbol(s,l.target,false);
    unsigned local=(unsigned)word(s,l.internal,1);
    if(local>1||(l.name&&l.target&&!strcmp(l.name,l.target)))bad(s,"invalid full CIR alias");
    l.internal=local!=0;if(!s->writing)m->links[j]=l;
  }
  for(size_t j=0;j<m->nvisibility&&!s->error;j++){
    CirVisibility v=s->writing?m->visibility[j]:(CirVisibility){0};
    if(s->writing&&v.weak_undefined)bad(s,"unsupported full CIR undefined weak visibility");
    v.name=symbol(s,v.name,false);
    static const FeVisibility modes[]={FE_VIS_DEFAULT,FE_VIS_HIDDEN,FE_VIS_INTERNAL,FE_VIS_PROTECTED};
    unsigned k=0;if(s->writing)while(k<4&&v.visibility!=modes[k])k++;
    k=(unsigned)word(s,k,1);if(k>=4)bad(s,"invalid full CIR ELF visibility");else v.visibility=modes[k];
    if(!s->writing)m->visibility[j]=v;
  }
}
typedef struct { const char *name;const CirFn *fn; } Def;
static int defcmp(const void *p,const void *q){
  return strcmp(((const Def *)p)->name,((const Def *)q)->name);
}
/* Duplicate names are rejected below, so ties are irrelevant. */
static inline int full_def_less(Def a,Def b){return strcmp(a.name,b.name)<0;}
AIR_DEFINE_SORT(full_def_sort,Def,full_def_less)
static const Def *getdef(const Def *defs,size_t n,const char *name){
  Def key={.name=name};return bsearch(&key,defs,n,sizeof key,defcmp);
}
/* Private-direct calls permit backend lifetime assumptions. Do not trust
 * their binding/prototype merely because an object claims the flag. */
static const char *bindings(const CirModule *m){
  size_t count=m->len+m->ndata+m->nlinks,used=0;
  Def *defs=calloc(count?count:1,sizeof *defs);if(!defs)return "cannot verify full CIR symbols";
  for(size_t n=0;n<m->len;n++)defs[used++]=(Def){m->fns[n]->name,m->fns[n]};
  for(size_t n=0;n<m->ndata;n++)defs[used++]=(Def){.name=m->data[n].name};
  for(size_t n=0;n<m->nlinks;n++)defs[used++]=(Def){.name=m->links[n].name};
  full_def_sort(defs,used);const char *why=NULL;
  for(size_t n=1;n<used;n++)if(!defcmp(defs+n-1,defs+n)){why="duplicate full CIR object definition";goto done;}
  for(size_t n=0;n<m->nlinks;n++)if(!getdef(defs,used,m->links[n].target)){
    why="undefined full CIR alias target";goto done;
  }
  for(size_t n=0;n<m->len;n++){
    const CirFn *f=m->fns[n];
    for(size_t b=0;b<f->len;b++)for(size_t j=0;j<f->blocks[b].len;j++){
      const CirInst *i=f->blocks[b].inst+j;
      if(i->op!=CIR_CALL||!i->call_flags)continue;
      const Def *d=getdef(defs,used,i->sym);
      if(i->call_flags==CIR_CALL_LTO_CANDIDATE&&d){why="full CIR external import names a local definition";goto done;}
      if(i->call_flags!=CIR_CALL_PRIVATE_DIRECT)continue;
      const CirFn *g=d?d->fn:NULL;
      if(!g||!g->internal||g->noipa||g->nparams!=cir_nargs(i)||!same(g->result,i->type)){
        why="invalid full CIR private-call binding";goto done;
      }
      for(size_t k=0;k<g->nparams;k++)if(!same(g->params[k],cir_arg_types(i)[k])){
        why="invalid full CIR private-call argument type";goto done;
      }
    }
  }
done:
  free(defs);return why;
}
const char *cir_full_artifact_write(FILE *dst,const CirModule *m){
  if(!dst||!m)return "missing full CIR artifact stream or module";
  IO io={.writing=true,.version=1};
  /* Use the oldest version sufficient for the whole module. In v2+ every
   * function uses the block-table encoding, even singleton ones. */
  for(size_t j=0;j<m->len&&io.version<3;j++){
    const CirFn *f=m->fns[j];
    if(f->len!=1||(f->blocks[0].len&&f->blocks[0].inst[f->blocks[0].len-1].op!=CIR_RETURN))
      io.version=2;
    for(size_t b=0;b<f->len&&io.version<3;b++)
      for(size_t k=0;k<f->blocks[b].len;k++){
        const CirInst *i=f->blocks[b].inst+k;
        if(i->op==CIR_COPY||(i->op==CIR_CALL&&!i->sym&&i->a)){io.version=3;break;}
      }
  }
  CirModule view=*m;module(&io,&view);
  if(!io.error)io.error=bindings(m);
  if(!io.error){
    int wrote=fwrite(io.buf,1,io.n,dst)==io.n;
    int flushed=fflush(dst)==0;
    if(!wrote||!flushed){
      bad(&io,"cannot write full CIR artifact");
      /* The stream has no path, so discard the partial artifact in place
         rather than leaving a truncated prefix for the caller to consume. */
      int fd=fileno(dst);
      if(fd>=0){
#if defined(_WIN32)
        (void)_chsize_s(fd,0);
#else
        (void)ftruncate(fd,0);
#endif
      }
    }
  }
  free(io.buf);return diagnostic(&io);
}
const char *cir_full_artifact_read(const void *src,size_t bytes,CirFullArtifact *out){
  if(!src||!out||bytes>CIR_FULL_ARTIFACT_MAX)return "missing or oversized full CIR artifact";
  IO io={.input=src,.cap=bytes};CirFullArtifact tmp={0};module(&io,&tmp.module);
  if(io.n!=bytes)bad(&io,"trailing bytes in full CIR artifact");
  if(!io.error)io.error=bindings(&tmp.module);
  if(io.error){releaseslabs(io.slabs);return diagnostic(&io);}
  tmp.storage=io.slabs;*out=tmp;return NULL;
}
void cir_full_artifact_dispose(CirFullArtifact *unit){
  if(unit){releaseslabs(unit->storage);*unit=(CirFullArtifact){0};}
}
