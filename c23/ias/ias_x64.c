/* AIR already encodes ordinary CIR instruction streams. These routines handle
 * the residual textual AT&T instructions in helpers and assembly fragments. */
#include "ias_x64.h"
#include "../../tools/assemblair/assemblair_ir.h"
#ifdef AIR_EXPERIMENTAL_ASSEMBLAIR
#include "../../tools/assemblair/assemblair.h"
#endif
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { AIR_X64_AVX, AIR_X64_AVX2, AIR_X64_AVX512F, AIR_X64_AVX512VL, AIR_X64_FMA };
enum { AIR_PREFIX_LEGACY, AIR_PREFIX_VEX, AIR_PREFIX_EVEX };
/* Final encoding fields, independent of mnemonic and operand spelling. A
 * negative route means that field is absent. Width selects the legacy operand
 * size, while W/L and pp specify the VEX or EVEX prefix bits explicitly. */
typedef struct {
  unsigned char width,opcode,map,mandatory,w,l,pp;
  short tail;
  signed char reg,rm,group,add,vvvv,imm;
  unsigned char immbytes,family,tuple_scale;
} AirIasFields;
enum { AIR_VECTOR_RM_EITHER, AIR_VECTOR_RM_MEMORY, AIR_VECTOR_RM_REGISTER,
       AIR_VECTOR_RM_REGISTER_SHORT };
enum { AIR_VECTOR_UNMASKED, AIR_VECTOR_MASK_REG, AIR_VECTOR_MASK_MEM };
typedef struct {
  const char *name;
  unsigned char width,count,feature,rm_mode,mask_mode,broadcast_bytes;
  AirIasFields fields;
  unsigned char reg_gpr,rm_gpr; /* Optional integer field widths in bytes; zero means vector. */
} AirIasVectorForm;
enum { AIR_OP_REG, AIR_OP_RM, AIR_OP_MEM, AIR_OP_ACC, AIR_OP_IMM, AIR_OP_S8,
       AIR_OP_U8, AIR_OP_CL, AIR_OP_ONE, AIR_OP_REGNZ, AIR_OP_R8H, AIR_OP_RM8H,
       AIR_OP_ST, AIR_OP_ST0, AIR_OP_ST1 };
enum { AIR_SYN_NULLARY, AIR_SYN_BYTE, AIR_SYN_QWORD, AIR_SYN_GPR, AIR_SYN_GPR_HIGH8,
       AIR_SYN_FIXED, AIR_SYN_PREFIX, AIR_SYN_STRING };
typedef struct {
  const char *name;
  unsigned char width,count,syntax,shape[4],operand_width[4];
  AirIasFields fields;
} AirIasLegacyForm;
typedef struct {
  AirIasFields near,short_rel,indirect;
  unsigned char short_length,near_length,has_indirect;
} AirIasBranchForm;
typedef struct { const char *name;unsigned code; } AirIasBranchName;
#include "x64_vex_forms.c" /* generated C source, compiled in this TU */
#include "x64_legacy_forms.c"


static unsigned char vex_fold(unsigned char c,bool fold){
  return fold&&c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;
}
static int vex_name_cmp(const char *s,const char *name,bool fold){
  while(*s&&vex_fold((unsigned char)*s,fold)==(unsigned char)*name){++s;++name;}
  return vex_fold((unsigned char)*s,fold)-(unsigned char)*name;
}
unsigned air_ias_x64_vector_form(const char *m,unsigned width,bool fold){
  if(!m||vex_fold((unsigned char)*m,fold)!='v')return 0;
  unsigned lo=0,hi=sizeof vex_forms/sizeof *vex_forms;
  while(lo<hi){
    unsigned mid=lo+(hi-lo)/2;
    const AirIasVectorForm *f=&vex_forms[mid];
    int cmp=vex_name_cmp(m,f->name,fold);
    if(cmp<0||(!cmp&&width<=f->width))hi=mid;
    else lo=mid+1;
  }
  if(lo>=sizeof vex_forms/sizeof *vex_forms||vex_name_cmp(m,vex_forms[lo].name,fold)||
     (width&&width!=vex_forms[lo].width))return 0;
  return lo+1;
}
unsigned air_ias_x64_vex_operand_arities(const char *name){
  unsigned mask=0;
  for(unsigned k=air_ias_x64_vector_form(name,0,true);
      k&&k<=sizeof vex_forms/sizeof *vex_forms;++k){
    const AirIasVectorForm *f=&vex_forms[k-1];
    if(vex_name_cmp(name,f->name,true))break;
    if(f->fields.family==AIR_PREFIX_VEX&&f->count>=3&&f->count<=4&&
       !f->reg_gpr&&!f->rm_gpr&&(f->fields.imm>=0||
         f->rm_mode==AIR_VECTOR_RM_EITHER||f->rm_mode==AIR_VECTOR_RM_MEMORY))
      mask|=1u<<f->count;
  }
  return mask;
}
static const AirIasVectorForm *vector_form_by_id(unsigned i){
  return i&&i<=sizeof vex_forms/sizeof *vex_forms?&vex_forms[i-1]:NULL;
}
bool air_ias_x64_vector_register(const char *t,bool fold,unsigned *num,unsigned *width){
  unsigned first=vex_fold((unsigned char)*t++,fold);
  if((first!='x'&&first!='y'&&first!='z')||vex_fold((unsigned char)*t++,fold)!='m'||
     vex_fold((unsigned char)*t++,fold)!='m'||*t<'0'||*t>'9')return false;
  unsigned n=(unsigned)(*t++-'0');
  if(n&&*t>='0'&&*t<='9')n=n*10+(unsigned)(*t++-'0');
  if(*t||n>=32)return false; /* Family-specific limits are checked after parsing. */
  *num=n;*width=first=='x'?16:first=='y'?32:64;
  return true;
}

bool air_ias_x64_vector_decorate(char *token,bool att,unsigned arg,AssemblairInsn *i){
  char *p=strchr(token,'{');
  if(!p)return true;
  if(arg>=4)return false;
  size_t len=strlen(p);
  if(p[1]=='1'){
    unsigned count=(len==6&&p[4]=='2')?2u:(len==6&&p[4]=='4')?4u:
                   (len==6&&p[4]=='8')?8u:(len==7&&p[4]=='1'&&p[5]=='6')?16u:0u;
    if(i->broadcast.count||!count||vex_fold((unsigned char)p[2],!att)!='t'||
       vex_fold((unsigned char)p[3],!att)!='o'||p[len-1]!='}')return false;
    i->broadcast.count=(unsigned char)count;
    i->broadcast.operand=(unsigned char)arg;
  }else{
    unsigned plain=att?5:4,k=att?2:1;
    /* Accept only {k1}..{k7} (GNU uses a '%' sigil), optionally followed
       by {z}. k0 is absence, not an explicit predicate. */
    if(i->mask.number||(len!=plain&&len!=plain+3)||
       (att&&p[1]!='%')||vex_fold((unsigned char)p[k],!att)!='k'||
       p[k+1]<'1'||p[k+1]>'7'||p[k+2]!='}')return false;
    bool zero=len!=plain;
    if(zero&&(p[plain]!='{'||vex_fold((unsigned char)p[plain+1],!att)!='z'||
              p[plain+2]!='}'))return false;
    i->mask.number=(unsigned char)(p[k+1]-'0');
    i->mask.operand=(unsigned char)arg;
    i->mask.zero=zero;
  }
  while(p>token&&isspace((unsigned char)p[-1]))--p;
  *p=0;
  return true;
}

int air_ias_x86_addr16(const AirX86Addr16 *a, unsigned char *dst, int64_t *disp_size) {
  return air_x86_addr16(a, dst, disp_size);
}

typedef struct {
  enum { OTHER, REG, MEM, IMM, SYMBOL, ST, HIGH8 } kind;
  int n, width, base, index, shift, rip, plt, indirect;
  uint64_t val;
  unsigned disp_bytes; /* 0 is the legacy/automatic ModR/M selection. */
  char sym[256];
} Operand;
_Static_assert(sizeof ((Operand *)0)->sym==ASSEMBLAIR_NAME_CAP,"IAS typed operand name width");
#ifndef AIR_IAS_X64_TYPED_ONLY
static char *trim(char *p) {
  while(isspace((unsigned char)*p))++p;
  char *end=p+strlen(p);
  while(end>p && isspace((unsigned char)end[-1]))--end;
  *end=0; return p;
}
static int num(const char *s,uint64_t *v){
  char *end; errno=0;
  if(!*s)return 0;
  if(*s=='-') *v=(uint64_t)strtoll(s,&end,0);
  else *v=strtoull(s,&end,0);
  return *end==0&&!errno;
}
static int named(const char *p,const char *prefix,int min,int max) {  unsigned n=0; size_t k=strlen(prefix);
  if(strncmp(p,prefix,k)||!isdigit((unsigned char)p[k]))return -1;
  p+=k;
  if(*p=='0'&&p[1])return -1;
  while(isdigit((unsigned char)*p)){ n=n*10+(*p++-'0'); if(n>(unsigned)max)return -1; }
  return !*p&&n>=(unsigned)min?(int)n:-1;
}
static int reg(const char *s, int *width){
  static const char *const names[4][8]={
    {"al","cl","dl","bl","spl","bpl","sil","dil"},
    {"ax","cx","dx","bx","sp","bp","si","di"},
    {"eax","ecx","edx","ebx","esp","ebp","esi","edi"},
    {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi"}};
  if(*s++!='%')return -1;
  for(int w=0;w<4;++w)for(int n=0;n<8;++n)
    if(!strcmp(s,names[w][n])){*width=1<<w;return n;}
  int r=named(s,"xmm",0,15);if(r>=0){*width=16;return r;}
  for(int n=8;n<16;++n) {
    char rn[6]={'r',0,0,0,0,0}; int i=1;
    if(n>=10)rn[i++]='1';
    rn[i++]=(char)('0'+n%10);
    for(int w=0;w<4;w++){rn[i]="bwd"[w]; if(!strcmp(rn,s)){*width=1<<w;return n;}}
  }return -1;
}
/* GNU suffix spellings are case-insensitive; the symbol before them is not. */
static int at_suffix(const char *p, const char *s) {
  for (; *s; s++, p++)
    if (!*p || tolower((unsigned char)*p) != tolower((unsigned char)*s))
      return 0;
  return 1;
}
static int symbol(char *s,Operand *o){
  o->val=0; /* A preceding numeric-literal probe may have consumed the numeric label prefix. */
  int numeric=isdigit((unsigned char)*s);
  if(numeric){
    const char *q=s;while(isdigit((unsigned char)*q))++q;
    if((*q!='f'&&*q!='b')||(q[1]&&q[1]!='+'&&q[1]!='-'))return 0;
  }else if(!(isalpha((unsigned char)*s)||*s=='_'||*s=='.'||*s=='$'))return 0;
  char *p=s+1;
  while(isalnum((unsigned char)*p)||*p=='.'||*p=='_'||*p=='$')++p;
  size_t len=(size_t)(p-s); if(len>=sizeof o->sym)return 0;
  memcpy(o->sym,s,len);o->sym[len]=0;
  if(at_suffix(p,"@PLT")){o->plt=1;p+=4;}
  if(*p && ((*p!='+'&&*p!='-')||!num(p,&o->val)))return 0;
  return (int64_t)o->val>=INT32_MIN&&(int64_t)o->val<=INT32_MAX;
}
static int parse(char *s,Operand *o){
  o->base=o->index=-1;
  if(*s=='*'){o->indirect=1;s=trim(s+1);}
  if(*s=='$'){o->kind=IMM;return num(s+1,&o->val);}
  if(*s=='%'){
    if(!strcmp(s,"%st")||!strcmp(s,"%st(0)")){o->kind=ST;return 1;}
    if(!strcmp(s,"%st(1)")){o->kind=ST;o->n=1;return 1;}
    if(s[1]&&s[2]=='h'&&!s[3]){
      const char *names="acdb", *h=strchr(names,s[1]);
      if(h){o->kind=HIGH8;o->n=(int)(h-names)+4;o->width=1;return 1;}
    }
    o->kind=REG;o->n=reg(s,&o->width);return o->n>=0;
  }
  char *p=strchr(s,'(');
  if(!p){o->kind=SYMBOL;return symbol(s,o);}
  *p++=0;
  if(*s&&!num(trim(s),&o->val)&&!symbol(s,o))return 0;
  char *e=strchr(p,')');if(!e||e[1])return 0;*e=0;
  char *ix=strchr(p,','); if(ix)*ix++=0;
  p=trim(p);int w;
  if(!strcmp(p,"%rip")){if(ix||o->plt)return 0;o->rip=1;}
  else if(*p && ((o->base=reg(p,&w))<0||w!=8))return 0;
  if(o->plt)return 0; /* @PLT is only valid for a direct branch target here. */
  if(ix){
    char *sc=strchr(ix,',');if(sc)*sc++=0;
    ix=trim(ix);if((o->index=reg(ix,&w))<0||w!=8||o->index==4)return 0;
    if(sc){uint64_t v;if(!num(trim(sc),&v)||(v!=1&&v!=2&&v!=4&&v!=8))return 0;
      o->shift=v==8?3:v==4?2:v==2?1:0;}
  }
  if(!o->rip&&o->base<0&&o->index<0)return 0;
  o->kind=MEM;return (int64_t)o->val>=INT32_MIN&&(int64_t)o->val<=INT32_MAX;
}
#endif
static void put(AirIasX64Insn *o,uint64_t x,unsigned n){
  while(n--){if(o->size<sizeof o->bytes)o->bytes[o->size]=(unsigned char)x;o->size++;x>>=8;}
}
static void fix(AirIasX64Insn *o,const Operand *a,AirX64FixupKind type){
  o->fixup_kind=type;o->reloc_offset=o->size;strcpy(o->symbol,a->sym);o->addend=(int64_t)a->val;
}
unsigned air_ias_x86_encode_address(const AirX86ResolvedAddr *a,unsigned char dst[6]) {
  return air_x86_encode_address(a,dst);
}
/* Defer PC bias until trailing immediates have been emitted: RIP refers to
 * the end of the whole instruction, not the end of the displacement. */
static void modrm(AirIasX64Insn *o,const Operand *a,int r) {
  if(a->kind==REG||a->kind==HIGH8||a->kind==ST){
    put(o,0xc0|((r&7)<<3)|(a->n&7),1);return;
  }
  if(a->rip){put(o,((r&7)<<3)|5,1);if(*a->sym)fix(o,a,AIR_X64_PC32);put(o,*a->sym?0:a->val,4);return;}
  /* A symbolic displacement must reserve disp32 even if a later .set
   * resolves to a small absolute number. This keeps layout stable. */
  AirX86AddrLayout l=air_x86_address_layout(a->base,a->index,(unsigned)a->shift,(unsigned)r,
                              (int64_t)a->val,a->disp_bytes,*a->sym!=0);
  for(unsigned i=0;i<l.size;++i)put(o,l.bytes[i],1);
  if(*a->sym)fix(o,a,AIR_X64_ABS32S);
  put(o,*a->sym?0:a->val,l.disp);
}
static void prefix(AirIasX64Insn *o,int width,int mandatory,int r,const Operand *a,int force){
  if(mandatory)put(o,mandatory,1);else if(width==2)put(o,0x66,1);
  int b=a->kind==REG?a->n:a->base;
  int rex=0x40+(width==8?8:0)+(r>=8?4:0)+(a->index>=8?2:0)+(b>=8?1:0);
  if(rex!=0x40||force)put(o,rex,1);
}
static int rm(const Operand *a,int w){return a->kind==MEM||(a->kind==REG&&a->width==w);}
static int byte_rex(const Operand *a){return a->kind==REG&&a->width==1&&a->n>=4;}
#ifndef AIR_IAS_X64_TYPED_ONLY
static int opwidth(const char *m,const char *name,int def) {
  size_t n=strlen(name);if(strncmp(m,name,n))return 0;if(!m[n])return def;
  if(m[n+1])return 0;
  return m[n]=='b'?1:m[n]=='w'?2:m[n]=='l'?4:m[n]=='q'?8:0;
}
#endif
static int fits(uint64_t u,int w){
  if(w==8)return 1;
  uint64_t mask=(UINT64_C(1)<<(w*8))-1;
  return u<=mask||u>=(~(mask>>1));
}
/* Put each descriptor-selected prefix ahead of the same opcode routing,
 * ModR/M/SIB emitter and trailing fields. A two-byte VEX cannot encode
 * the extended base/index, other maps, or the W bit. */
static int emit_fields_with_decor(AirIasX64Insn *out,const AirIasFields *f,
                                  const Operand *const *a,unsigned mask,unsigned broadcast_bytes){
  const Operand empty={.base=-1,.index=-1};
  const Operand *rm=f->rm>=0?a[f->rm]:&empty;
  const Operand *ext=f->add>=0?a[f->add]:rm;
  unsigned reg=f->reg>=0?(unsigned)a[f->reg]->n:f->group>=0?(unsigned)f->group:0;
  Operand scaled;
  if(f->family==AIR_PREFIX_EVEX){
    unsigned scale=broadcast_bytes?broadcast_bytes:f->tuple_scale;
    if(!scale)return 0;
    /* NOEVSR forms leave encoded vvvv/V' all ones. */
    unsigned v=f->vvvv>=0?(unsigned)a[f->vvvv]->n:0;
    unsigned r=!(reg&8),rp=!(reg&16);
    unsigned b=rm->kind==REG?!(rm->n&8):rm->base<8;
    unsigned x=rm->kind==REG?!(rm->n&16):rm->index<8;
    /* Only validated decorations supply aaa/z or set memory EVEX.b.
       For reg/rm the X extension carries r/m bit 4; with memory it
       extends the SIB index as usual. */
    put(out,0x62,1);
    put(out,r<<7|x<<6|b<<5|rp<<4|f->map,1);
    put(out,(unsigned)f->w<<7|((~v&15u)<<3)|4u|f->pp,1);
    put(out,mask|(unsigned)f->l<<5|(broadcast_bytes?0x10u:0u)|(!(v&16u))<<3,1);
    /* Compress only a based disp8*N. RIP-relative and no-base addressing
       have fixed disp32, irrespective of how small the original offset is. */
    if(rm->kind==MEM&&rm->base>=0&&rm->disp_bytes==0&&
       (rm->val||(rm->base&7)==5)){
      scaled=*rm;
      int64_t disp=(int64_t)rm->val;
      int64_t quot=disp/scale;
      if(disp%scale==0&&quot>=INT8_MIN&&quot<=INT8_MAX){
        scaled.val=(uint64_t)quot;
        scaled.disp_bytes=1;
      }else scaled.disp_bytes=4;
      rm=&scaled;
    }
  }else if(f->family==AIR_PREFIX_VEX){
    unsigned r=reg<8,x=rm->index<8,b=(rm->kind==REG?rm->n:rm->base)<8;
    /* NOVSR forms reserve vvvv as 1111 in the instruction bytes. */
    unsigned src=f->vvvv>=0?(unsigned)a[f->vvvv]->n:0;
    unsigned v=(~src&15u)<<3;
    unsigned common=v|(unsigned)f->l<<2|f->pp;
    if(f->map==1&&!f->w&&x&&b){
      put(out,0xc5,1);
      put(out,r<<7|common,1);
    }else{
      put(out,0xc4,1);
      put(out,r<<7|x<<6|b<<5|f->map,1);
      put(out,(unsigned)f->w<<7|common,1);
    }
  }else{
    int force=byte_rex(ext)||(f->reg>=0&&byte_rex(a[f->reg]));
    bool high=ext->kind==HIGH8||(f->reg>=0&&a[f->reg]->kind==HIGH8);
    /* A high byte register cannot coexist with any source of a REX prefix.
       The guard depends on actual operands, not the mnemonic using them. */
    if(high&&(force||f->width==8||reg>=8||
       (ext->kind==REG?ext->n:ext->base)>=8||ext->index>=8))return 0;
    prefix(out,f->width,f->mandatory,(int)reg,ext,force);
    if(f->map)put(out,0x0f,1);
    if(f->map>1)put(out,f->map==2?0x38:0x3a,1);
  }
  put(out,f->opcode+(f->add>=0?a[f->add]->n&7:0),1);
  if(f->tail>=0)put(out,(unsigned)f->tail,1);
  if(f->rm>=0)modrm(out,rm,(int)reg);
  if(f->imm>=0)put(out,a[f->imm]->val,f->immbytes);
  return 1;
}
static int emit_fields(AirIasX64Insn *out,const AirIasFields *f,const Operand *const *a){
  return emit_fields_with_decor(out,f,a,0,0);
}

static bool scalar_operand(const Operand *a,unsigned kind,int width,unsigned ibytes){
  switch(kind){
    case AIR_OP_REG:return a->kind==REG&&a->width==width;
    case AIR_OP_RM:return rm(a,width);
    case AIR_OP_MEM:return a->kind==MEM;
    case AIR_OP_ACC:return a->kind==REG&&a->width==width&&!a->n;
    case AIR_OP_CL:return a->kind==REG&&a->width==1&&a->n==1;
    case AIR_OP_U8:return a->kind==IMM&&a->val<256;
    case AIR_OP_ONE:return a->kind==IMM&&a->val==1;
    case AIR_OP_REGNZ:return a->kind==REG&&a->width==width&&a->n;
    case AIR_OP_R8H:return a->kind==HIGH8||(a->kind==REG&&a->width==1);
    case AIR_OP_RM8H:return a->kind==HIGH8||rm(a,1);
    case AIR_OP_ST:return a->kind==ST;
    case AIR_OP_ST0:return a->kind==ST&&a->n==0;
    case AIR_OP_ST1:return a->kind==ST&&a->n==1;
    case AIR_OP_IMM:
      if(a->kind!=IMM)return false;
      if(width==8&&ibytes==4)return (uint64_t)(int64_t)(int32_t)a->val==a->val;
      return fits(a->val,(int)ibytes);
    case AIR_OP_S8:
      if(a->kind!=IMM||!fits(a->val,width))return false;
      return (uint64_t)(int64_t)(int8_t)a->val==
             (width==8?a->val:(uint64_t)(int64_t)(width==4?(int32_t)a->val:(int16_t)a->val));
    default:return false;
  }
}
static const AirIasLegacyForm *first_scalar(const char *name,unsigned w){
  unsigned lo=0,hi=sizeof legacy_forms/sizeof *legacy_forms;
  while(lo<hi){
    unsigned mid=lo+(hi-lo)/2;
    const AirIasLegacyForm *f=&legacy_forms[mid];
    int cmp=strcmp(f->name,name);
    if(cmp<0||(!cmp&&f->width<w))lo=mid+1;else hi=mid;
  }
  return legacy_forms+lo;
}
static int encode_scalar(AirIasX64Insn *out,const char *name,unsigned width,
                         const Operand *const *args,unsigned count){
  const AirIasLegacyForm *end=legacy_forms+sizeof legacy_forms/sizeof *legacy_forms;
  for(const AirIasLegacyForm *f=first_scalar(name,width);
      f<end&&f->width==width&&!strcmp(f->name,name);++f){
    if(f->count!=count)continue;
    unsigned j;
    for(j=0;j<count;++j){
      unsigned w=f->operand_width[j]?f->operand_width[j]:width;
      if(!scalar_operand(args[j],f->shape[j],(int)w,f->fields.immbytes))break;
    }
    if(j==count)return emit_fields(out,&f->fields,args);
  }
  return 0;
}
/* Only a same-statement current-location expression can choose short form
 * here. The object writer owns symbol layout, so unresolved symbols always
 * reserve the selected near displacement before any relocation is applied. */
static int encode_branch(AirIasX64Insn *o,const Operand *a,unsigned code,bool rex_w){
  const AirIasBranchForm *f=&branch_forms[code];
  const Operand *args[]={a};
  if(a->indirect){
    if(rex_w||!f->has_indirect||!rm(a,8))return 0;
    return emit_fields(o,&f->indirect,args);
  }
  if(a->kind!=SYMBOL)return 0;
  AirIasFields near=f->near;
  if(rex_w)near.width=8;
  if(!a->plt&&a->sym[0]=='.'&&!a->sym[1]){
    int64_t delta=(int64_t)a->val;
    int sl=f->short_length,nl=f->near_length+rex_w;
    if(!rex_w&&sl&&delta-sl>=-128&&delta-sl<=127){
      emit_fields(o,&f->short_rel,args);put(o,(uint64_t)(delta-sl),1);return 1;
    }
    if(delta-nl<INT32_MIN)return 0;
    emit_fields(o,&near,args);put(o,(uint64_t)(delta-nl),4);return 1;
  }
  emit_fields(o,&near,args);
  fix(o,a,AIR_X64_PLT32);put(o,0,4);return 1;
}
#ifndef AIR_IAS_X64_TYPED_ONLY
static int branch_from_name(const char *m){
  if(*m!='j'&&*m!='c')return -1;
  unsigned lo=0,hi=sizeof branch_names/sizeof *branch_names;
  while(lo<hi){
    unsigned mid=lo+(hi-lo)/2;
    int cmp=strcmp(m,branch_names[mid].name);
    if(!cmp)return (int)branch_names[mid].code;
    if(cmp<0)hi=mid;else lo=mid+1;
  }
  return -1;
}
static const AirIasLegacyForm *legacy_text_name(const char *m){
  const AirIasLegacyForm *end=legacy_forms+sizeof legacy_forms/sizeof *legacy_forms;
  const AirIasLegacyForm *f=first_scalar(m,0);
  return f!=end&&!strcmp(f->name,m)?f:NULL;
}
/* Forms the generated CSV slice does not carry yet. Kept here, next to the
 * shared field emitter, so the generated table stays untouched. */
static int encode_extra(AirIasX64Insn *out,const char *m,const Operand *a,int n){
  if(!strcmp(m,"int3")){
    if(n)return 0;
    put(out,0xcc,1);return 1;
  }
  if(!strcmp(m,"pushf")){
    if(n)return 0;
    put(out,0x9c,1);return 1;
  }
  if(!strcmp(m,"cmpxchg")){
    if(n!=2||a[0].kind!=REG)return 0;
    unsigned w=(unsigned)a[0].width;
    if(!rm(&a[1],w))return 0;
    const Operand *args[2]={a+1,a};
    AirIasFields f={w,(unsigned char)(w==1?0xb0:0xb1),1,0,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if(!strncmp(m,"prefetch",8)){
    int g=!strcmp(m,"prefetchnta")?0:!strcmp(m,"prefetcht0")?1:
          !strcmp(m,"prefetcht1")?2:!strcmp(m,"prefetcht2")?3:-1;
    if(n!=1||a[0].kind!=MEM||g<0)return 0;
    const Operand *args[1]={a};
    AirIasFields f={0,0x18,1,0,0,0,0,-1,-1,0,g,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if(!strcmp(m,"movdqu")){
    if(n!=2)return 0;
    if(a[1].kind==REG&&a[1].width==16&&(a[0].kind==MEM||(a[0].kind==REG&&a[0].width==16))){
      const Operand *args[2]={a,a+1};
      AirIasFields f={0,0x6f,1,0xf3,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
      return emit_fields(out,&f,args);
    }
    if(a[0].kind==REG&&a[0].width==16&&(a[1].kind==MEM||(a[1].kind==REG&&a[1].width==16))){
      const Operand *args[2]={a+1,a};
      AirIasFields f={0,0x7f,1,0xf3,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
      return emit_fields(out,&f,args);
    }
    return 0;
  }
  if(!strcmp(m,"imul")&&n==3&&a[0].kind==IMM&&a[2].kind==REG){
    unsigned w=(unsigned)a[2].width;
    if(!rm(&a[1],w))return 0;
    int64_t v=(int64_t)a[0].val;
    bool s8=w!=1&&v>=INT8_MIN&&v<=INT8_MAX;
    const Operand *args[3]={a+1,a+2,a};
    AirIasFields f={w,(unsigned char)(s8?0x6b:0x69),0,0,0,0,0,-1,1,0,-1,-1,-1,2,
                    (unsigned char)(s8?1:w==2?2:4),AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  return 0;
}
static int encode_text_form(AirIasX64Insn *out,const char *m,const Operand *a,int n){
  int extra=encode_extra(out,m,a,n);
  if(extra)return extra>0?1:0;
  const AirIasLegacyForm *f=legacy_text_name(m);
  unsigned suffix=0;
  if(!f){
    char base[24];
    size_t len=strlen(m);
    if(len<2||len>=sizeof base)return 0;
    memcpy(base,m,len-1);base[len-1]=0;
    suffix=(unsigned)opwidth(m,base,0);
    if(!suffix)return 0;
    f=legacy_text_name(base);
    if(!f)return 0;
    if(f->syntax!=AIR_SYN_GPR&&f->syntax!=AIR_SYN_GPR_HIGH8&&
       !(f->syntax==AIR_SYN_QWORD&&suffix==8))return 0;
  }
  unsigned w=suffix;
  if(!w){
    if(f->syntax==AIR_SYN_BYTE)w=1;
    else if(f->syntax==AIR_SYN_QWORD)w=8;
    else if(f->syntax==AIR_SYN_FIXED)w=f->width;
    else if(f->syntax==AIR_SYN_GPR||f->syntax==AIR_SYN_GPR_HIGH8){
      if(f->syntax==AIR_SYN_GPR_HIGH8&&n==2&&(a[0].kind==HIGH8||a[1].kind==HIGH8))w=1;
      else if(n>=2&&a[1].kind==REG)w=(unsigned)a[1].width;
      else if(n>=1&&a[0].kind==REG)w=(unsigned)a[0].width;
    }
  }
  const Operand *args[3];
  for(int j=0;j<n;++j)args[j]=a+n-1-j;
  return encode_scalar(out,f->name,w,args,(unsigned)n);
}
static int encode_text(char *m,Operand *a,int n,AirIasX64Insn *o){
  if(n==1){
    int code=branch_from_name(m);
    if(code>=0)return encode_branch(o,a,(unsigned)code,false);
  }
  for(int j=0;j<n;++j)if(a[j].indirect)return 0;
  return encode_text_form(o,m,a,n);
}

#endif
static int finish(int status,AirIasX64Insn *out){
  if(status!=1||out->size>sizeof out->bytes)return 0;
  if(out->fixup_kind==AIR_X64_PC32||out->fixup_kind==AIR_X64_PLT32)
    out->addend-=(long long)(out->size-out->reloc_offset);
  return 1;
}
#ifndef AIR_IAS_X64_TYPED_ONLY
/* Only the verified mnemonic path uses vector parsing and four operands.
 * Keep YMM out of the legacy integer/SSE register classifier. */
static bool vector_att_operand(char *text,AssemblairOperand *arg,unsigned *width){
  if(*text=='%'&&air_ias_x64_vector_register(text+1,false,&arg->vec.number,&arg->vec.width)){
    arg->kind=ASSEMBLAIR_VECTOR;
    if(!*width)*width=arg->vec.width;
    return true;
  }
  Operand a={0};
  if(!parse(text,&a)||a.indirect||a.sym[0])return false;
  if(a.kind==IMM){arg->kind=ASSEMBLAIR_IMMEDIATE;arg->immediate=a.val;return true;}
  if(a.kind==REG){
    *arg=(AssemblairOperand){.kind=ASSEMBLAIR_REGISTER,.gpr={(unsigned)a.n,(unsigned)a.width}};
    return true;
  }
  if(a.kind!=MEM)return false;
  arg->kind=ASSEMBLAIR_MEMORY;
  arg->memory=(AssemblairMemory){.base=a.base,.index=a.index,.scale=1u<<a.shift,
      .displacement=(int64_t)a.val,.rip_relative=a.rip};
  return true;
}
int air_ias_x64_encode(const char *insn,AirIasX64Insn *out){
  if(!insn||!out)return -1;
#ifdef AIR_EXPERIMENTAL_ASSEMBLAIR
  /* The surrounding IAS still owns source framing, labels and fixup layout.
   * Keep the wider GAS parser for syntax outside the shared statement model. */
  AssemblairInsn typed;
  if(assemblair_parse(ASSEMBLAIR_ATT,insn,&typed)==ASSEMBLAIR_OK &&
     air_ias_x64_encode_typed(&typed,out)==1)return 1;
#endif
  char buf[1024];size_t len=strlen(insn);if(len>=sizeof buf)return 0;
  memcpy(buf,insn,len+1);char *m=trim(buf),*p=m;while(*p&&!isspace((unsigned char)*p))p++;
  if(!*m)return -1;
  if(*p)*p++=0;
  p=trim(p);
  memset(out,0,sizeof *out);
  if(*m=='r'){
    const AirIasLegacyForm *prefix_row=legacy_text_name(m);
    if(prefix_row&&prefix_row->syntax==AIR_SYN_PREFIX){
      /* A standalone encoded prefix remains valid for literal asm;
         inline spelling may only prefix an admitted string instruction. */
      emit_fields(out,&prefix_row->fields,NULL);
      if(!*p)return 1;
      const AirIasLegacyForm *body=legacy_text_name(p);
      if(!body||body->syntax!=AIR_SYN_STRING)return 0;
      return finish(emit_fields(out,&body->fields,NULL),out);
    }
  }
  bool vex=air_ias_x64_vector_form(m,0,false)!=0;
  char *tokens[4];
  Operand a[3]={{0}};int n=0;
  if(*p)for(;;){
    char *start=p;int depth=0;
    while(*p){if(*p==','&&!depth)break;if(*p=='(')depth++;if(*p==')'&&--depth<0)return -1;p++;}
    int more=*p!=0;if(more)*p++=0;
    if(depth||!*trim(start)||n==(vex?4:3))return -1;
    if(vex)tokens[n]=trim(start);
    else if(!parse(trim(start),a+n))return 0;
    ++n;
    if(!more)break;
  }
  if(vex){
    AssemblairInsn i={.opcode=ASSEMBLAIR_VECTOR_INSN,.count=(unsigned)n};
    for(int k=0;k<n;++k)
      if(!air_ias_x64_vector_decorate(tokens[n-1-k],true,(unsigned)k,&i)||
         !vector_att_operand(tokens[n-1-k],&i.arg[k],&i.width))return 0;
    i.vector_form=air_ias_x64_select_vector_form(m,false,&i);
    return air_ias_x64_encode_typed(&i,out);
  }
  return finish(encode_text(m,a,n,out),out);
}

#endif
/* Typed entry validation is independent of the legacy GNU parser. Typed
 * symbols are named references, never character sequences to be evaluated
 * as expressions (not even the GNU current-location operand). */
static bool typed_sym_head(unsigned char c){
  return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_'||c=='.';
}
static bool typed_symbol(const char *s){
  const char *end=memchr(s,0,ASSEMBLAIR_NAME_CAP);
  if(!end||!typed_sym_head((unsigned char)*s)||(end==s+1&&*s=='.'))return false;
  for(const char *p=s+1;p<end;p++){
    unsigned char c=(unsigned char)*p;
    if(!typed_sym_head(c)&&!(c>='0'&&c<='9')&&c!='$')return false;
  }
  return true;
}
static bool typed_gpr(const AssemblairOperand *a,unsigned w){
  return a->kind==ASSEMBLAIR_REGISTER&&a->gpr.number<16&&a->gpr.width==w;
}
static bool typed_memory(const AssemblairMemory *m){
  if(m->base< -1||m->base>=16||m->index< -1||m->index>=16||m->index==4||
     m->displacement<INT32_MIN||m->displacement>INT32_MAX)return false;
  if(m->scale!=1&&(m->index<0||(m->scale!=2&&m->scale!=4&&m->scale!=8)))return false;
  if(m->disp_width!=ASSEMBLAIR_DISP_AUTO&&m->disp_width!=ASSEMBLAIR_DISP8&&
     m->disp_width!=ASSEMBLAIR_DISP32)return false;
  if(m->disp_width==ASSEMBLAIR_DISP8&&
     (m->base<0||m->displacement<INT8_MIN||m->displacement>INT8_MAX))return false;
  if(m->rip_relative)
    return m->base==-1&&m->index==-1&&(!m->rip_symbol[0]||typed_symbol(m->rip_symbol));
  return !m->rip_symbol[0]&&(m->base>=0||m->index>=0);
}
static bool typed_vector(const AssemblairOperand *a,unsigned w,unsigned limit){
  return a->kind==ASSEMBLAIR_VECTOR&&a->vec.number<limit&&a->vec.width==w;
}
static bool typed_vector_form(const AssemblairInsn *i,const AirIasVectorForm *f){
  if(!f||i->count!=f->count||i->width!=f->width)return false;
  const AirIasFields *e=&f->fields;
  const AssemblairOperand *args=i->arg,*rm=args+e->rm;
  if(i->mask.number){
    if(e->family!=AIR_PREFIX_EVEX||i->mask.number>7)return false;
    if(f->mask_mode==AIR_VECTOR_MASK_REG){
      if(i->mask.operand!=e->reg)return false;
    }else if(f->mask_mode==AIR_VECTOR_MASK_MEM){
      if(i->mask.operand!=e->rm||rm->kind!=ASSEMBLAIR_MEMORY||i->mask.zero)return false;
    }else return false;
  }else if(i->mask.zero)return false;
  if(i->broadcast.count&&(!f->broadcast_bytes||e->family!=AIR_PREFIX_EVEX||
     i->broadcast.operand!=e->rm||rm->kind!=ASSEMBLAIR_MEMORY||
     (unsigned)i->broadcast.count*f->broadcast_bytes!=f->width))return false;
  unsigned limit=e->family==AIR_PREFIX_EVEX?32u:16u;
  if((e->reg>=0?!(f->reg_gpr?typed_gpr(args+e->reg,f->reg_gpr):
                             typed_vector(args+e->reg,f->width,limit)):e->group<0)||
     (e->vvvv>=0&&!typed_vector(args+e->vvvv,f->width,limit)))return false;
  bool rm_reg=f->rm_gpr?typed_gpr(rm,f->rm_gpr):typed_vector(rm,f->width,limit);
  if(f->rm_mode==AIR_VECTOR_RM_REGISTER_SHORT){
    /* This descriptor reverses the two explicit register fields. Only use
       it if the original high r/m would need a C4 prefix and the reverse
       low r/m permits C5. The generator pairs it with the original route. */
    if(!rm_reg||rm->vec.number>=8||args[e->reg].vec.number<8)return false;
  }else if(f->rm_mode==AIR_VECTOR_RM_REGISTER){
    if(!rm_reg)return false;
  }else if((f->rm_mode==AIR_VECTOR_RM_MEMORY||!rm_reg)&&
     (rm->kind!=ASSEMBLAIR_MEMORY||rm->memory.rip_symbol[0]||!typed_memory(&rm->memory)||
      (e->family==AIR_PREFIX_EVEX&&rm->memory.disp_width==ASSEMBLAIR_DISP8)))return false;
  return e->imm<0||(args[e->imm].kind==ASSEMBLAIR_IMMEDIATE&&fits(args[e->imm].immediate,1));
}
static unsigned select_vector_form(const char *name,bool fold,const AssemblairInsn *i,bool vex_only){
  if(!i||!i->width)return 0;
  unsigned first=air_ias_x64_vector_form(name,i->width,fold);
  for(unsigned k=first;k&&k<=sizeof vex_forms/sizeof *vex_forms;++k){
    const AirIasVectorForm *f=&vex_forms[k-1];
    if(f->width!=i->width||vex_name_cmp(name,f->name,fold))break;
    if((!vex_only||f->fields.family==AIR_PREFIX_VEX)&&typed_vector_form(i,f))return k;
  }
  return 0;
}
unsigned air_ias_x64_select_vector_form(const char *name,bool fold,const AssemblairInsn *i){
  return select_vector_form(name,fold,i,false);
}
unsigned air_ias_x64_select_vex_form(const char *name,const AssemblairInsn *i){
  return select_vector_form(name,true,i,true);
}
bool air_ias_x64_typed_shape(const AssemblairInsn *i){
  if(!i||(unsigned)i->opcode>ASSEMBLAIR_VECTOR_INSN)return false;
  if(i->opcode==ASSEMBLAIR_VECTOR_INSN)return typed_vector_form(i,vector_form_by_id(i->vector_form));
  if(i->opcode==ASSEMBLAIR_RET||i->opcode==ASSEMBLAIR_NOP)return !i->width&&!i->count;
  if(i->opcode>=ASSEMBLAIR_CALL&&i->opcode<=ASSEMBLAIR_JNE)
    return !i->width&&i->count==1&&
      i->arg[0].kind==ASSEMBLAIR_SYMBOL&&typed_symbol(i->arg[0].symbol.name);
  unsigned w=i->width;const AssemblairOperand *d=i->arg,*s=d+1;
  if(i->count!=2||(w!=1&&w!=2&&w!=4&&w!=8))return false;
  if(i->opcode==ASSEMBLAIR_LEA)
    return w>=2&&typed_gpr(d,w)&&s->kind==ASSEMBLAIR_MEMORY&&typed_memory(&s->memory);
  if(i->opcode==ASSEMBLAIR_MOV){
    if(d->kind==ASSEMBLAIR_MEMORY)
      return typed_memory(&d->memory)&&(typed_gpr(s,w)||s->kind==ASSEMBLAIR_IMMEDIATE);
    if(s->kind==ASSEMBLAIR_MEMORY)return typed_gpr(d,w)&&typed_memory(&s->memory);
  }
  if(!typed_gpr(d,w))return false;
  if(i->opcode==ASSEMBLAIR_MOVABS)return w==8&&s->kind==ASSEMBLAIR_IMMEDIATE;
  return s->kind==ASSEMBLAIR_IMMEDIATE||typed_gpr(s,w);
}
static Operand lower_typed(const AssemblairOperand *src){
  Operand o={.base=-1,.index=-1};
  switch(src->kind){
    case ASSEMBLAIR_REGISTER:o.kind=REG;o.n=(int)src->gpr.number;o.width=(int)src->gpr.width;break;
    case ASSEMBLAIR_VECTOR:o.kind=REG;o.n=(int)src->vec.number;o.width=(int)src->vec.width;break;
    case ASSEMBLAIR_IMMEDIATE:o.kind=IMM;o.val=src->immediate;break;
    case ASSEMBLAIR_SYMBOL:
      o.kind=SYMBOL;o.val=(uint64_t)(int64_t)src->symbol.addend;o.plt=src->symbol.plt;
      memcpy(o.sym,src->symbol.name,sizeof o.sym);break;
    case ASSEMBLAIR_MEMORY:{
      const AssemblairMemory *m=&src->memory;
      o.kind=MEM;o.base=m->base;o.index=m->index;o.rip=m->rip_relative;
      o.shift=m->scale==8?3:m->scale==4?2:m->scale==2?1:0;
      o.val=(uint64_t)m->displacement;o.disp_bytes=(unsigned)m->disp_width;
      if(m->rip_symbol[0])memcpy(o.sym,m->rip_symbol,sizeof o.sym);
      break;
    }
  }
  return o;
}
static int encode_vector(AirIasX64Insn *out,const AssemblairInsn *i){
  const AirIasVectorForm *f=vector_form_by_id(i->vector_form); /* typed_vector_form already proved it */
  Operand operands[4];
  const Operand *args[4];
  for(unsigned j=0;j<i->count;++j){operands[j]=lower_typed(i->arg+j);args[j]=operands+j;}
  unsigned mask=i->mask.number|((unsigned)i->mask.zero<<7);
  return emit_fields_with_decor(out,&f->fields,args,mask,
                                i->broadcast.count?f->broadcast_bytes:0);
}
int air_ias_x64_encode_typed(const AssemblairInsn *i,AirIasX64Insn *out){
  if(!out||!air_ias_x64_typed_shape(i))return -1;
  AirIasX64Insn encoded={0};
  Operand a={0},b={0};
  if(i->count==2){a=lower_typed(i->arg+1);b=lower_typed(i->arg);}
  else if(i->count==1)a=lower_typed(i->arg);
  int status=0;
  unsigned op=(unsigned)i->opcode;
  if(op<sizeof scalar_form_names/sizeof *scalar_form_names&&scalar_form_names[op]){
    const Operand *args[]={&b,&a};
    status=encode_scalar(&encoded,scalar_form_names[op],i->width,args,i->count);
  }else switch(i->opcode){
    case ASSEMBLAIR_VECTOR_INSN:status=encode_vector(&encoded,i);break;
    case ASSEMBLAIR_CALL:status=encode_branch(&encoded,&a,AIR_X64_BRANCH_CALL,false);break;
    case ASSEMBLAIR_JMP:status=encode_branch(&encoded,&a,AIR_X64_BRANCH_JMP,false);break;
    case ASSEMBLAIR_JE:status=encode_branch(&encoded,&a,4,false);break;
    case ASSEMBLAIR_JNE:status=encode_branch(&encoded,&a,5,false);break;
    default:return -1;
  }
  if(!finish(status,&encoded))return 0;
  *out=encoded;
  return 1;
}

static bool scalar_fold_name(const char *mnemonic,char name[16]){
  if(!mnemonic)return false;
  size_t len=strlen(mnemonic);
  if(len>=16)return false;
  for(size_t i=0;i<=len;++i)name[i]=(char)vex_fold((unsigned char)mnemonic[i],true);
  return true;
}

int air_ias_x64_encode_vex_rrr(const char *name,unsigned width,unsigned regs,
                               AirIasX64Insn *out) {
  if(width ? (width!=16&&width!=32)||!out||regs>=0x1000 : out||regs)return 0;
  AssemblairInsn i={.opcode=ASSEMBLAIR_VECTOR_INSN,.width=width,.count=3};
  for(unsigned n=0;n<i.count;++n){
    i.arg[n].kind=ASSEMBLAIR_VECTOR;
    i.arg[n].vec.number=(regs>>(4*n))&15;
    i.arg[n].vec.width=width;
  }
  for(unsigned n=air_ias_x64_vector_form(name,width,true);
      n&&n<=sizeof vex_forms/sizeof *vex_forms;++n){
    const AirIasVectorForm *f=&vex_forms[n-1];
    if(vex_name_cmp(name,f->name,true)||(width&&f->width!=width))break;
    const AirIasFields *e=&f->fields;
    if(e->family!=AIR_PREFIX_VEX||f->count!=i.count||
       f->rm_mode==AIR_VECTOR_RM_MEMORY||e->reg<0||e->vvvv<0||e->imm>=0)continue;
    if(!width)return 1;
    if(!typed_vector_form(&i,f))continue;
    i.vector_form=n;
    return air_ias_x64_encode_typed(&i,out)==1;
  }
  return 0;
}

int air_ias_x64_encode_plain_rr(const char *mnemonic, unsigned opcode,
                               bool reg_is_dst, unsigned width,
                               unsigned dst, unsigned src, bool guest_byte_rex_w,
                               AirIasX64Insn *out) {
  if(!out||!mnemonic||opcode>UINT8_MAX||dst>31||src>31||
     (width!=1&&width!=2&&width!=4&&width!=8))return 0;
  bool dh=(dst&16)!=0,sh=(src&16)!=0;
  dst &= 15;
  src &= 15;
  if((dh&&(width!=1||dst<4||dst>7))||(sh&&(width!=1||src<4||src>7)))return 0;
  char name[16];
  if(!scalar_fold_name(mnemonic,name))return 0;
  unsigned reg=reg_is_dst?0:1,rm=1-reg;
  const AirIasLegacyForm *end=legacy_forms+sizeof legacy_forms/sizeof *legacy_forms;
  for(const AirIasLegacyForm *f=first_scalar(name,width);
      f<end&&f->width==width&&!strcmp(f->name,name);++f){
    AirIasFields fields=f->fields;
    if(f->count!=2||f->operand_width[reg]||f->operand_width[rm]||
       (f->shape[reg]!=AIR_OP_REG&&f->shape[reg]!=AIR_OP_R8H)||
       (f->shape[rm]!=AIR_OP_RM&&f->shape[rm]!=AIR_OP_RM8H)||
       fields.family!=AIR_PREFIX_LEGACY||fields.width!=width||fields.opcode!=opcode||
       fields.reg!=(int)reg||fields.rm!=(int)rm||fields.map||fields.mandatory||
       fields.tail>=0||fields.group>=0||fields.add>=0||fields.imm>=0||fields.vvvv>=0)continue;
    Operand d={.kind=dh?HIGH8:REG,.n=(int)dst,.width=(int)width,.base=-1,.index=-1};
    Operand src_op={.kind=sh?HIGH8:REG,.n=(int)src,.width=(int)width,.base=-1,.index=-1};
    const Operand *args[]={&d,&src_op};
    /* Byte opcodes ignore W. Preserve the old prefix only when it cannot
     * reinterpret AH..BH. The encoder still owns REX.R and REX.B. */
    if(width==1&&guest_byte_rex_w&&!dh&&!sh)fields.width=8;
    AirIasX64Insn encoded={0};
    if(!emit_fields(&encoded,&fields,args))return dh||sh?-1:0;
    if(!finish(1,&encoded))return 0;
    *out=encoded;
    return 1;
  }
  return 0;
}

int air_ias_x64_encode_group_ri(const char *mnemonic, unsigned opcode,
                               unsigned group, unsigned width, unsigned dst,
                               int64_t value, AirIasX64Insn *out){
  if(!out||!dst||dst>=16||(width!=4&&width!=8)||group>7||
     value<INT32_MIN||value>INT32_MAX)return 0;
  bool small=value>=INT8_MIN&&value<=INT8_MAX;
  if(opcode!=(small?0x83u:0x81u))return 0;
  char name[16];
  if(!scalar_fold_name(mnemonic,name))return 0;
  const AirIasLegacyForm *end=legacy_forms+sizeof legacy_forms/sizeof *legacy_forms;
  for(const AirIasLegacyForm *f=first_scalar(name,width);
      f<end&&f->width==width&&!strcmp(f->name,name);++f){
    const AirIasFields *fields=&f->fields;
    if(f->count!=2||f->operand_width[0]||f->operand_width[1]||
       f->shape[0]!=AIR_OP_RM||f->shape[1]!=(small?AIR_OP_S8:AIR_OP_IMM)||
       fields->family!=AIR_PREFIX_LEGACY||fields->width!=width||fields->opcode!=opcode||
       fields->reg>=0||fields->rm!=0||fields->group!=(int)group||fields->imm!=1||
       fields->immbytes!=(small?1:4)||fields->map||fields->mandatory||
       fields->tail>=0||fields->add>=0||fields->vvvv>=0)continue;
    Operand d={.kind=REG,.n=(int)dst,.width=(int)width,.base=-1,.index=-1};
    Operand i={.kind=IMM,.val=(uint64_t)value,.base=-1,.index=-1};
    const Operand *args[]={&d,&i};
    AirIasX64Insn encoded={0};
    if(!finish(emit_fields(&encoded,fields,args),&encoded))return 0;
    *out=encoded;
    return 1;
  }
  return 0;
}

int air_ias_x64_encode_symbol_branch(const AssemblairSymbol *target,
                                    unsigned branch,bool rex_w,AirIasX64Insn *out){
  if(!out||!target||branch>AIR_X64_BRANCH_CALL||!typed_symbol(target->name))return -1;
  Operand a={.kind=SYMBOL,.base=-1,.index=-1,.val=(uint64_t)(int64_t)target->addend,
             .plt=target->plt};
  memcpy(a.sym,target->name,sizeof a.sym);
  AirIasX64Insn encoded={0};
  int status=encode_branch(&encoded,&a,branch,rex_w);
  if(!finish(status,&encoded))return 0;
  *out=encoded;
  return 1;
}
