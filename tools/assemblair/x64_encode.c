/* Shared x86-64 instruction encoding kernels and verified form tables.
 * Dialect parsers (AT&T in ias_x64.c, HolyC/AT&T in assemblair.c) live above
 * this layer and pass structured operands or AssemblairInsn records here. */
#include "x64_encode.h"
#include "assemblair_ir.h"
#include <ctype.h>
#include <limits.h>
#include <stdint.h>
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

typedef AirX64Operand Operand;
_Static_assert(sizeof ((Operand *)0)->sym==ASSEMBLAIR_NAME_CAP,"x64 typed operand name width");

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

unsigned air_x64_round_mode(const char *s) {
  static const char *const modes[]={"{rn-sae}","{rd-sae}","{ru-sae}","{rz-sae}","{sae}"};
  for(unsigned j=0;j<sizeof modes/sizeof *modes;++j)if(!strcmp(s,modes[j]))return j+1;
  return 0;
}

bool air_ias_x64_vector_decorate(char *token,bool att,unsigned arg,AssemblairInsn *i){
  char *p=strchr(token,'{');
  if(!p)return true;
  if(arg>=4)return false;
  size_t len=strlen(p);
  if(p[1]=='1'){
    unsigned count=(len==6&&p[4]=='2')?2u:(len==6&&p[4]=='4')?4u:
                   (len==6&&p[4]=='8')?8u:(len==7&&p[4]=='1'&&p[5]=='6')?16u:
                   (len==7&&p[4]=='3'&&p[5]=='2')?32u:0u;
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
  if(a->kind==AIR_X64_OP_REG||a->kind==AIR_X64_OP_HIGH8||a->kind==AIR_X64_OP_ST){
    put(o,0xc0|((r&7)<<3)|(a->n&7),1);return;
  }
  if(a->rip){put(o,((r&7)<<3)|5,1);if(*a->sym)fix(o,a,a->gotpcrel?AIR_X64_GOTPCREL:AIR_X64_PC32);put(o,*a->sym?0:a->val,4);return;}
  /* A symbolic displacement must reserve disp32 even if a later .set
   * resolves to a small absolute number. This keeps layout stable. */
  AirX86AddrLayout l=air_x86_address_layout(a->base,a->index,(unsigned)a->shift,(unsigned)r,
                              (int64_t)a->val,a->disp_bytes,*a->sym!=0);
  for(unsigned i=0;i<l.size;++i)put(o,l.bytes[i],1);
  if(*a->sym)fix(o,a,a->tpoff?AIR_X64_TPOFF32:a->addr32?AIR_X64_ABS32:AIR_X64_ABS32S);
  put(o,*a->sym?0:a->val,l.disp);
}
static void prefix(AirIasX64Insn *o,int width,int mandatory,int r,const Operand *a,int force){
  if(mandatory)put(o,mandatory,1);else if(width==2)put(o,0x66,1);
  int b=a->kind==AIR_X64_OP_REG?a->n:a->base;
  int rex=0x40+(width==8?8:0)+(r>=8?4:0)+(a->index>=8?2:0)+(b>=8?1:0);
  if(rex!=0x40||force)put(o,rex,1);
}
static int rm(const Operand *a,int w){return a->kind==AIR_X64_OP_MEM||(a->kind==AIR_X64_OP_REG&&a->width==w);}
static int byte_rex(const Operand *a){return a->kind==AIR_X64_OP_REG&&a->width==1&&a->n>=4;}
static int opwidth(const char *m,const char *name,int def) {
  size_t n=strlen(name);if(strncmp(m,name,n))return 0;if(!m[n])return def;
  if(m[n+1])return 0;
  return m[n]=='b'?1:m[n]=='w'?2:m[n]=='l'?4:m[n]=='q'?8:0;
}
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
  const Operand *rm_op=f->rm>=0?a[f->rm]:&empty;
  const Operand *ext=f->add>=0?a[f->add]:rm_op;
  unsigned reg=f->reg>=0?(unsigned)a[f->reg]->n:f->group>=0?(unsigned)f->group:0;
  Operand scaled;
  if(rm_op->kind==AIR_X64_OP_MEM){
    if(rm_op->segment && rm_op->segment!=0x64 && rm_op->segment!=0x65)return 0;
    if((int64_t)rm_op->val<INT32_MIN ||
       ((int64_t)rm_op->val>INT32_MAX&&!(rm_op->addr32&&rm_op->val<=UINT32_MAX)))return 0;
    if(rm_op->segment)put(out,rm_op->segment,1);
    if(rm_op->addr32)put(out,0x67,1);
    /* POPCNT/TZCNT/LZCNT with a word operand require both 66 and F3.
       Keep the same canonical ordering for normal and segmented memory. */
    if(f->width==2&&f->mandatory&&f->mandatory!=0x66)put(out,0x66,1);
  }
  if(f->family==AIR_PREFIX_EVEX){
    unsigned scale=broadcast_bytes?broadcast_bytes:f->tuple_scale;
    if(!scale)return 0;
    /* NOEVSR forms leave encoded vvvv/V' all ones. */
    unsigned v=f->vvvv>=0?(unsigned)a[f->vvvv]->n:0;
    unsigned r=!(reg&8),rp=!(reg&16);
    unsigned b=rm_op->kind==AIR_X64_OP_REG?!(rm_op->n&8):rm_op->base<8;
    unsigned x=rm_op->kind==AIR_X64_OP_REG?!(rm_op->n&16):rm_op->index<0||!(rm_op->index&8);
    if(rm_op->vector_index_width)v=(v&15u)|(rm_op->index&16);
    /* Only validated decorations supply aaa/z or set memory EVEX.b.
       For reg/rm the X extension carries r/m bit 4; with memory it
       extends the SIB index as usual. */
    put(out,0x62,1);
    put(out,r<<7|x<<6|b<<5|rp<<4|f->map,1);
    put(out,(unsigned)f->w<<7|((~v&15u)<<3)|4u|f->pp,1);
    put(out,mask|(unsigned)f->l<<5|(broadcast_bytes?0x10u:0u)|(!(v&16u))<<3,1);
    /* Compress only a based disp8*N. RIP-relative and no-base addressing
       have fixed disp32, irrespective of how small the original offset is. */
    if(rm_op->kind==AIR_X64_OP_MEM&&rm_op->base>=0&&!*rm_op->sym&&rm_op->disp_bytes==0&&
       (rm_op->val||(rm_op->base&7)==5)){
      scaled=*rm_op;
      int64_t disp=(int64_t)rm_op->val;
      int64_t quot=disp/scale;
      if(disp%scale==0&&quot>=INT8_MIN&&quot<=INT8_MAX){
        scaled.val=(uint64_t)quot;
        scaled.disp_bytes=1;
      }else scaled.disp_bytes=4;
      rm_op=&scaled;
    }
  }else if(f->family==AIR_PREFIX_VEX){
    unsigned r=reg<8,x=rm_op->index<8,b=(rm_op->kind==AIR_X64_OP_REG?rm_op->n:rm_op->base)<8;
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
    bool high=ext->kind==AIR_X64_OP_HIGH8||(f->reg>=0&&a[f->reg]->kind==AIR_X64_OP_HIGH8);
    /* A high byte register cannot coexist with any source of a REX prefix.
       The guard depends on actual operands, not the mnemonic using them. */
    if(high&&(force||f->width==8||reg>=8||
       (ext->kind==AIR_X64_OP_REG?ext->n:ext->base)>=8||ext->index>=8))return 0;
    prefix(out,f->width,f->mandatory,(int)reg,ext,force);
    if(f->map)put(out,0x0f,1);
    if(f->map>1)put(out,f->map==2?0x38:0x3a,1);
  }
  put(out,f->opcode+(f->add>=0?a[f->add]->n&7:0),1);
  if(f->tail>=0)put(out,(unsigned)f->tail,1);
  if(f->rm>=0)modrm(out,rm_op,(int)reg);
  if(f->imm>=0)put(out,a[f->imm]->val,f->immbytes);
  return 1;
}
static int emit_fields(AirIasX64Insn *out,const AirIasFields *f,const Operand *const *a){
  return emit_fields_with_decor(out,f,a,0,0);
}

static bool scalar_operand(const Operand *a,unsigned kind,int width,unsigned ibytes){
  switch(kind){
    case AIR_OP_REG:return a->kind==AIR_X64_OP_REG&&a->width==width;
    case AIR_OP_RM:return rm(a,width);
    case AIR_OP_MEM:return a->kind==AIR_X64_OP_MEM;
    case AIR_OP_ACC:return a->kind==AIR_X64_OP_REG&&a->width==width&&!a->n;
    case AIR_OP_CL:return a->kind==AIR_X64_OP_REG&&a->width==1&&a->n==1;
    case AIR_OP_U8:return a->kind==AIR_X64_OP_IMM&&a->val<256;
    case AIR_OP_ONE:return a->kind==AIR_X64_OP_IMM&&a->val==1;
    case AIR_OP_REGNZ:return a->kind==AIR_X64_OP_REG&&a->width==width&&a->n;
    case AIR_OP_R8H:return a->kind==AIR_X64_OP_HIGH8||(a->kind==AIR_X64_OP_REG&&a->width==1);
    case AIR_OP_RM8H:return a->kind==AIR_X64_OP_HIGH8||rm(a,1);
    case AIR_OP_ST:return a->kind==AIR_X64_OP_ST;
    case AIR_OP_ST0:return a->kind==AIR_X64_OP_ST&&a->n==0;
    case AIR_OP_ST1:return a->kind==AIR_X64_OP_ST&&a->n==1;
    case AIR_OP_IMM:
      if(a->kind!=AIR_X64_OP_IMM)return false;
      if(width==8&&ibytes==4)return (uint64_t)(int64_t)(int32_t)a->val==a->val;
      return fits(a->val,(int)ibytes);
    case AIR_OP_S8:
      if(a->kind!=AIR_X64_OP_IMM||!fits(a->val,width))return false;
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
      if(!scalar_operand(args[j],f->shape[j],(int)w,f->fields.immbytes)){
        /* Legacy byte encodings accept AH/CH/DH/BH wherever the
           register field is otherwise unrestricted. emit_fields enforces
           the architectural no-REX rule for the complete instruction. */
        if(w!=1||args[j]->kind!=AIR_X64_OP_HIGH8||
           (f->shape[j]!=AIR_OP_REG&&f->shape[j]!=AIR_OP_RM))break;
      }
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
  if(a->kind!=AIR_X64_OP_SYMBOL)return 0;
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
bool air_x64_direct_branch_has_near(const char *m){
  int branch=branch_from_name(m);return branch>=0&&branch<=AIR_X64_BRANCH_JMP;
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
  if(!strcmp(m,"rdpmc")){
    if(n)return 0;
    put(out,0x0f,1);put(out,0x33,1);return 1;
  }
  if(!strncmp(m,"aes",3)||!strcmp(m,"pclmulqdq")){
    int op=!strcmp(m,"aesimc")?0xdb:!strcmp(m,"aesenc")?0xdc:
           !strcmp(m,"aesenclast")?0xdd:!strcmp(m,"aesdec")?0xde:
           !strcmp(m,"aesdeclast")?0xdf:!strcmp(m,"aeskeygenassist")?0xdf:
           !strcmp(m,"pclmulqdq")?0x44:-1;
    bool imm=!strcmp(m,"aeskeygenassist")||!strcmp(m,"pclmulqdq");
    unsigned k=imm?1:0;
    if(op<0||n!=(imm?3:2)||a[k+1].kind!=AIR_X64_OP_REG||
       a[k+1].width!=16||!rm(a+k,16)||
       (imm&&(a[0].kind!=AIR_X64_OP_IMM||a[0].val>255)))return 0;
    const Operand *args[3]={a+k,a+k+1,a};
    AirIasFields f={0,(unsigned char)op,imm?3:2,0x66,0,0,0,-1,1,0,-1,-1,-1,
                    imm?2:-1,imm?1:0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if(!strcmp(m,"emms")){
    if(n)return 0;
    put(out,0x0f,1);put(out,0x77,1);return 1;
  }
  if(!strcmp(m,"xgetbv")){
    if(n)return 0;
    put(out,0x0f,1);put(out,0x01,1);put(out,0xd0,1);return 1;
  }
  if(!strcmp(m,"cpuid")||!strcmp(m,"rdtsc")||!strcmp(m,"rdtscp")||
     !strcmp(m,"lfence")||!strcmp(m,"mfence")||!strcmp(m,"sfence")){
    if(n)return 0;
    put(out,0x0f,1);
    if(!strcmp(m,"cpuid")){put(out,0xa2,1);return 1;}
    if(!strcmp(m,"rdtsc")){put(out,0x31,1);return 1;}
    if(!strcmp(m,"rdtscp")){put(out,0x01,1);put(out,0xf9,1);return 1;}
    put(out,0xae,1);
    put(out,!strcmp(m,"lfence")?0xe8:!strcmp(m,"mfence")?0xf0:0xf8,1);
    return 1;
  }
  if(!strncmp(m,"bswap",5)&&(!m[5]||((m[5]=='l'||m[5]=='q')&&!m[6]))){
    if(n!=1||a[0].kind!=AIR_X64_OP_REG)return 0;
    unsigned w=(unsigned)a[0].width;
    if(w!=4&&w!=8)return 0;
    if((m[5]=='l'&&w!=4)||(m[5]=='q'&&w!=8))return 0;
    const Operand *args[1]={a};
    AirIasFields f={w,0xc8,1,0,0,0,0,-1,-1,-1,-1,0,-1,-1,0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if(!strncmp(m,"xadd",4)&&(!m[4]||((m[4]=='b'||m[4]=='w'||m[4]=='l'||m[4]=='q')&&!m[5]))){
    if(n!=2||a[0].kind!=AIR_X64_OP_REG)return 0;
    unsigned w=(unsigned)a[0].width;
    if(m[4]&&opwidth(m,"xadd",0)!=(int)w)return 0;
    if(!rm(&a[1],w))return 0;
    const Operand *args[2]={a+1,a};
    AirIasFields f={w,(unsigned char)(w==1?0xc0:0xc1),1,0,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if((!strncmp(m,"popcnt",6)&&(!m[6]||((m[6]=='w'||m[6]=='l'||m[6]=='q')&&!m[7])))||
     (!strncmp(m,"tzcnt",5)&&(!m[5]||((m[5]=='w'||m[5]=='l'||m[5]=='q')&&!m[6])))||
     (!strncmp(m,"lzcnt",5)&&(!m[5]||((m[5]=='w'||m[5]=='l'||m[5]=='q')&&!m[6])))){
    if(n!=2||a[1].kind!=AIR_X64_OP_REG)return 0;
    unsigned w=(unsigned)a[1].width;
    if(w!=2&&w!=4&&w!=8)return 0;
    const char *base=m[0]=='p'?"popcnt":m[0]=='t'?"tzcnt":"lzcnt";
    size_t bl=strlen(base);
    if(m[bl]&&opwidth(m,base,0)!=(int)w)return 0;
    if(!rm(&a[0],w))return 0;
    if(w==2&&a[0].kind!=AIR_X64_OP_MEM)put(out,0x66,1);
    const Operand *args[2]={a,a+1};
    unsigned char op=m[0]=='p'?0xb8:m[0]=='t'?0xbc:0xbd;
    AirIasFields f={a[0].kind==AIR_X64_OP_MEM?w:w==2?4u:w,op,1,0xf3,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if(!strncmp(m,"cmpxchg",7)&&(!m[7]||((m[7]=='b'||m[7]=='w'||m[7]=='l'||m[7]=='q')&&!m[8]))){
    if(n!=2||(a[0].kind!=AIR_X64_OP_REG&&a[0].kind!=AIR_X64_OP_HIGH8))return 0;
    unsigned w=(unsigned)a[0].width;
    if(w!=1&&w!=2&&w!=4&&w!=8)return 0;
    if(m[7]&&opwidth(m,"cmpxchg",0)!=(int)w)return 0;
    if(!rm(&a[1],w)&&!(w==1&&a[1].kind==AIR_X64_OP_HIGH8))return 0;
    const Operand *args[2]={a+1,a};
    AirIasFields f={w,(unsigned char)(w==1?0xb0:0xb1),1,0,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if(!strncmp(m,"prefetch",8)){
    int g=!strcmp(m,"prefetchnta")?0:!strcmp(m,"prefetcht0")?1:
          !strcmp(m,"prefetcht1")?2:!strcmp(m,"prefetcht2")?3:-1;
    if(n!=1||a[0].kind!=AIR_X64_OP_MEM||g<0)return 0;
    const Operand *args[1]={a};
    AirIasFields f={0,0x18,1,0,0,0,0,-1,-1,0,g,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if((!strcmp(m,"movd")||!strcmp(m,"movq"))&&n==2){
    bool to_xmm=a[1].kind==AIR_X64_OP_REG&&a[1].width==16;
    bool from_xmm=a[0].kind==AIR_X64_OP_REG&&a[0].width==16;
    if(to_xmm!=from_xmm) {
      const Operand *xmm=to_xmm?a+1:a,*other=to_xmm?a:a+1;
      if(other->kind==AIR_X64_OP_REG&&(other->width==4||other->width==8)){
        unsigned w=(unsigned)other->width;
        if(!strcmp(m,"movq")&&w!=8)return 0;
        const Operand *args[2]={other,xmm};
        AirIasFields f={w,(unsigned char)(to_xmm?0x6e:0x7e),1,0x66,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
        return emit_fields(out,&f,args);
      }
    }
  }
  /* Legacy SSE register/memory scalar arithmetic and packed moves.
     Operand spelling uses the XMM register class (not GPR width). */
  if(!strcmp(m,"movapd")||!strcmp(m,"movupd")||!strcmp(m,"movups")||
     !strcmp(m,"movss")||!strcmp(m,"movsd")||
     !strcmp(m,"addss")||!strcmp(m,"addsd")||
     !strcmp(m,"subss")||!strcmp(m,"subsd")||
     !strcmp(m,"mulss")||!strcmp(m,"mulsd")||
     !strcmp(m,"divss")||!strcmp(m,"divsd")||
     !strcmp(m,"sqrtss")||!strcmp(m,"sqrtsd")){
    if(n!=2)return 0;
    bool move=!strncmp(m,"mov",3), aligned=!strcmp(m,"movapd");
    bool packed=aligned||!strcmp(m,"movupd")||!strcmp(m,"movups");
    bool load=a[1].kind==AIR_X64_OP_REG&&a[1].width==16&&rm(a,16);
    bool store=move&&a[0].kind==AIR_X64_OP_REG&&a[0].width==16&&a[1].kind==AIR_X64_OP_MEM;
    if(!load&&!store)return 0;
    unsigned char pre=packed?(!strcmp(m,"movups")?0:0x66):m[strlen(m)-1]=='s'?0xf3:0xf2;
    unsigned char op=move?(aligned?0x28:0x10)+(store?1:0):
      !strncmp(m,"add",3)?0x58:!strncmp(m,"sub",3)?0x5c:
      !strncmp(m,"mul",3)?0x59:!strncmp(m,"div",3)?0x5e:0x51;
    const Operand *args[2]={store?a+1:a,store?a:a+1};
    AirIasFields f={0,op,1,pre,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if(!strcmp(m,"cmpxchg8b")||!strcmp(m,"cmpxchg16b")){
    if(n!=1||a[0].kind!=AIR_X64_OP_MEM)return 0;
    const Operand *args[1]={a};
    AirIasFields f={m[7]=='1'?8u:0u,0xc7,1,0,0,0,0,-1,-1,0,1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
    return emit_fields(out,&f,args);
  }
  if(!strcmp(m,"movdqu")){
    if(n!=2)return 0;
    if(a[1].kind==AIR_X64_OP_REG&&a[1].width==16&&(a[0].kind==AIR_X64_OP_MEM||(a[0].kind==AIR_X64_OP_REG&&a[0].width==16))){
      const Operand *args[2]={a,a+1};
      AirIasFields f={0,0x6f,1,0xf3,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
      return emit_fields(out,&f,args);
    }
    if(a[0].kind==AIR_X64_OP_REG&&a[0].width==16&&(a[1].kind==AIR_X64_OP_MEM||(a[1].kind==AIR_X64_OP_REG&&a[1].width==16))){
      const Operand *args[2]={a+1,a};
      AirIasFields f={0,0x7f,1,0xf3,0,0,0,-1,1,0,-1,-1,-1,-1,0,AIR_PREFIX_LEGACY,0};
      return emit_fields(out,&f,args);
    }
    return 0;
  }
  if(!strcmp(m,"imul")&&n==3&&a[0].kind==AIR_X64_OP_IMM&&a[2].kind==AIR_X64_OP_REG){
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
  /* For a segmented absolute MOV, the accumulator-only moffs encoding
     is required if the 64-bit offset cannot be represented by disp32. */
  if(n==2&&(!strncmp(m,"mov",3))){
    const Operand *mem=a[0].kind==AIR_X64_OP_MEM?a:a+1;
    const Operand *acc=mem==a?a+1:a;
    if(mem->kind==AIR_X64_OP_MEM&&mem->segment&&!mem->rip&&mem->base<0&&mem->index<0&&
       acc->kind==AIR_X64_OP_REG&&acc->n==0&&acc->width<=8&&
       (!strncmp(m,"movabs",6)||mem->addr32||(!*mem->sym&&(int64_t)mem->val!=(int32_t)mem->val))){
      bool explicit_abs=!strncmp(m,"movabs",6);
      if(opwidth(m,explicit_abs?"movabs":"mov",acc->width)!=acc->width||mem->tpoff)return 0;
      if(mem->addr32&&((int64_t)mem->val<INT32_MIN||((int64_t)mem->val>INT32_MAX&&mem->val>UINT32_MAX)))return 0;
      put(out,mem->segment,1);
      if(mem->addr32)put(out,0x67,1);
      if(acc->width==2)put(out,0x66,1);
      if(acc->width==8)put(out,0x48,1);
      put(out,(mem==a?0xa0:0xa2)+(acc->width!=1),1);
      if(*mem->sym)fix(out,mem,mem->addr32?AIR_X64_ABS32:AIR_X64_ABS64);
      put(out,*mem->sym?0:mem->val,mem->addr32?4:8);
      return 1;
    }
  }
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
      if(f->syntax==AIR_SYN_GPR_HIGH8&&n==2&&(a[0].kind==AIR_X64_OP_HIGH8||a[1].kind==AIR_X64_OP_HIGH8))w=1;
      else if(n>=2&&a[1].kind==AIR_X64_OP_REG)w=(unsigned)a[1].width;
      else if(n>=1&&a[0].kind==AIR_X64_OP_REG)w=(unsigned)a[0].width;
    }
  }
  const Operand *args[3];
  for(int j=0;j<n;++j)args[j]=a+n-1-j;
  return encode_scalar(out,f->name,w,args,(unsigned)n);
}

unsigned air_x64_legacy_prefix_count(const AirIasX64Insn *out){
  unsigned p=0;
  while(p<out->size&&p<sizeof out->bytes){
    unsigned b=out->bytes[p];
    if(b!=0x64&&b!=0x65&&b!=0x66&&b!=0x67&&b!=0xf0&&b!=0xf2&&b!=0xf3)break;
    ++p;
  }
  return p;
}
static int finish(int status,AirIasX64Insn *out){
  if(status!=1||out->size>sizeof out->bytes)return 0;
  if(out->fixup_kind==AIR_X64_PC32||out->fixup_kind==AIR_X64_PLT32||out->fixup_kind==AIR_X64_GOTPCREL)
    out->addend-=(long long)(out->size-out->reloc_offset);
  return 1;
}

int air_x64_encode_prefix_string(const char *prefix_name,const char *body_name,
                                 AirIasX64Insn *out){
  if(!prefix_name||*prefix_name!='r')return -1;
  const AirIasLegacyForm *prefix_row=legacy_text_name(prefix_name);
  if(!prefix_row||prefix_row->syntax!=AIR_SYN_PREFIX)return -1;
  /* A standalone encoded prefix remains valid for literal asm;
     inline spelling may only prefix an admitted string instruction. */
  emit_fields(out,&prefix_row->fields,NULL);
  if(!body_name||!*body_name)return 1;
  const AirIasLegacyForm *body=legacy_text_name(body_name);
  if(!body||body->syntax!=AIR_SYN_STRING)return 0;
  return finish(emit_fields(out,&body->fields,NULL),out);
}

/* AVX-512 predicate-register instructions use VEX, not EVEX. Their
 * b/w/d/q suffix controls W/pp, not a vector lane width. KMOV has a
 * different prefix matrix when one endpoint is a general-purpose register.
 * Validate the actual operand classes before reusing ModRM and fixup code. */
  enum { BINARY, UNARY, SHIFT, MOVE, UNPACK };
  static const struct { const char *name; uint8_t opcode, family; } mask_rows[] = {
    {"kand",0x41,BINARY},{"kandn",0x42,BINARY},{"kor",0x45,BINARY},
    {"kxnor",0x46,BINARY},{"kxor",0x47,BINARY},{"kadd",0x4a,BINARY},
    {"knot",0x44,UNARY},{"kortest",0x98,UNARY},{"ktest",0x99,UNARY},
    {"kshiftl",0x32,SHIFT},{"kshiftr",0x30,SHIFT},{"kmov",0x90,MOVE},
    {"kunpck",0x4b,UNPACK}
  };
unsigned air_x64_mask_form(const char *m,bool fold) {
  char name[16];
  if (!m || strlen(m)>=sizeof name) return 0;
  if (fold) {
    for (size_t j=0;j<=strlen(m);j++) name[j]=(char)tolower((unsigned char)m[j]);
    m=name;
  }
  for (size_t j=0;j<sizeof mask_rows/sizeof *mask_rows;j++) {
    size_t len=strlen(mask_rows[j].name);
    if (strncmp(m,mask_rows[j].name,len)) continue;
    const char *s=m+len,*suffixes="bwdq",*v=strchr(suffixes,*s);
    if (!*s || !v) continue;
    unsigned size=(unsigned)(v-suffixes);
    if (mask_rows[j].family==UNPACK) {
      if (size==3 || s[1]!=suffixes[size+1] || s[2]) continue;
    } else if (s[1]) continue;
    return 1+(unsigned)j*4+size;
  }
  return 0;
}
static int encode_mask(unsigned id,const Operand *a,int n,AirIasX64Insn *out) {
    if (!id || id>4*sizeof mask_rows/sizeof *mask_rows || n<2 || n>3) return 0;
    int fam=mask_rows[(id-1)/4].family, op=mask_rows[(id-1)/4].opcode, size=(id-1)%4;
    if (fam==UNPACK && size==3) return 0;
    AirIasFields f={.family=AIR_PREFIX_VEX,.opcode=op,.map=1,
      .w=size>=2,.pp=!(size&1),.tail=-1,.reg=n-1,.rm=0,.group=-1,
      .add=-1,.vvvv=-1,.imm=-1};
    if (fam==MOVE) {
      if (n!=2) return 0;
      bool sk=a[0].kind==AIR_X64_OP_MASK, dk=a[1].kind==AIR_X64_OP_MASK;
      if (!sk && !dk) return 0;
      int other=dk?0:1;
      if (a[other].kind==AIR_X64_OP_REG) {
        if (a[other].width!=(size==3?8:4)) return 0;
        f.opcode=dk?0x92:0x93;
        f.pp=size>=2 ? 3 : f.pp;
        f.w=size==3;
      } else if (a[other].kind==AIR_X64_OP_MEM || a[other].kind==AIR_X64_OP_SYMBOL) {
        if (a[other].plt) return 0;
        if (!dk){ f.opcode=0x91;f.rm=1;f.reg=0; }
      } else if (!(sk && dk)) return 0;
    } else {
      int first=0;
      if (fam==SHIFT) {
        if (n!=3 || a[0].kind!=AIR_X64_OP_IMM || a[0].val>255) return 0;
        first=1;f.map=3;f.pp=1;f.w=size&1;f.opcode+=size>=2;
        f.rm=1;f.imm=0;f.immbytes=1;
      } else if (fam==UNARY) {
        if (n!=2) return 0;
      } else {
        if (n!=3) return 0;
        f.vvvv=1;f.l=1;
        if (fam==UNPACK && size==2) f.pp=0;
      }
      for (int k=first;k<n;k++) if (a[k].kind!=AIR_X64_OP_MASK) return 0;
    }
    Operand regs[3];
    const Operand *fields[3]={0};
    for (int k=0;k<n;k++) {
      if (a[k].kind==AIR_X64_OP_MASK || a[k].kind==AIR_X64_OP_SYMBOL) {
        regs[k]=a[k];
        regs[k].kind=a[k].kind==AIR_X64_OP_MASK ? AIR_X64_OP_REG : AIR_X64_OP_MEM;
        fields[k]=regs+k;
      } else fields[k]=a+k;
    }
    return !out || emit_fields(out,&f,fields);
}

int air_x64_encode_text_ops(const char *mnemonic,const AirX64Operand *a,int n,
                            AirIasX64Insn *out){
  if(n==1){
    int code=branch_from_name(mnemonic);
    if(code>=0)return finish(encode_branch(out,a,(unsigned)code,false),out);
  }
  for(int j=0;j<n;++j)if(a[j].indirect)return 0;
  for(int j=0;j<n;++j)if(a[j].vector_index_width)return 0;
  if (*mnemonic=='k') return finish(encode_mask(air_x64_mask_form(mnemonic,false),a,n,out),out);
  for(int j=0;j<n;++j)if(a[j].kind==AIR_X64_OP_MASK||a[j].kind==AIR_X64_OP_MMX||a[j].vector_index_width)return 0;
  return finish(encode_text_form(out,mnemonic,a,n),out);
}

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
  if(m->tpoff&&(!m->segment||!m->based_symbol||m->rip_relative))return false;
  if(m->vector_index_width||(m->segment&&m->segment!=0x64&&m->segment!=0x65))return false;
  if(m->base< -1||m->base>=16||m->index< -1||m->index>=16||m->index==4||
     m->displacement<INT32_MIN||m->displacement>INT32_MAX)return false;
  if(m->scale!=1&&(m->index<0||(m->scale!=2&&m->scale!=4&&m->scale!=8)))return false;
  if(m->disp_width!=ASSEMBLAIR_DISP_AUTO&&m->disp_width!=ASSEMBLAIR_DISP8&&
     m->disp_width!=ASSEMBLAIR_DISP32)return false;
  if(m->disp_width==ASSEMBLAIR_DISP8&&
     (m->base<0||m->displacement<INT8_MIN||m->displacement>INT8_MAX))return false;
  if(m->based_symbol)return !m->rip_relative && (m->segment||m->base>=0||m->index>=0) &&
      m->disp_width!=ASSEMBLAIR_DISP8 && m->rip_symbol[0] && typed_symbol(m->rip_symbol);
  if(m->rip_relative)
    return m->base==-1&&m->index==-1&&(!m->rip_symbol[0]||typed_symbol(m->rip_symbol));
  return !m->rip_symbol[0]&&(m->segment||m->base>=0||m->index>=0);
}
static bool typed_vector(const AssemblairOperand *a,unsigned w,unsigned limit){
  return a->kind==ASSEMBLAIR_VECTOR&&a->vec.number<limit&&a->vec.width==w;
}
static bool typed_vector_form(const AssemblairInsn *i,const AirIasVectorForm *f){
  if(!f||i->round_mode||i->count!=f->count||i->width!=f->width)return false;
  const AirIasFields *e=&f->fields;
  const AssemblairOperand *args=i->arg,*rm_op=args+e->rm;
  if(i->mask.number){
    if(e->family!=AIR_PREFIX_EVEX||i->mask.number>7)return false;
    if(f->mask_mode==AIR_VECTOR_MASK_REG){
      if(i->mask.operand!=e->reg)return false;
    }else if(f->mask_mode==AIR_VECTOR_MASK_MEM){
      if(i->mask.operand!=e->rm||rm_op->kind!=ASSEMBLAIR_MEMORY||i->mask.zero)return false;
    }else return false;
  }else if(i->mask.zero)return false;
  if(i->broadcast.count&&(!f->broadcast_bytes||e->family!=AIR_PREFIX_EVEX||
     i->broadcast.operand!=e->rm||rm_op->kind!=ASSEMBLAIR_MEMORY||
     (unsigned)i->broadcast.count*f->broadcast_bytes!=f->width))return false;
  unsigned limit=e->family==AIR_PREFIX_EVEX?32u:16u;
  if((e->reg>=0?!(f->reg_gpr?typed_gpr(args+e->reg,f->reg_gpr):
                             typed_vector(args+e->reg,f->width,limit)):e->group<0)||
     (e->vvvv>=0&&!typed_vector(args+e->vvvv,f->width,limit)))return false;
  bool rm_reg=f->rm_gpr?typed_gpr(rm_op,f->rm_gpr):typed_vector(rm_op,f->width,limit);
  if(f->rm_mode==AIR_VECTOR_RM_REGISTER_SHORT){
    /* This descriptor reverses the two explicit register fields. Only use
       it if the original high r/m would need a C4 prefix and the reverse
       low r/m permits C5. The generator pairs it with the original route. */
    if(!rm_reg||rm_op->vec.number>=8||args[e->reg].vec.number<8)return false;
  }else if(f->rm_mode==AIR_VECTOR_RM_REGISTER){
    if(!rm_reg)return false;
  }else if((f->rm_mode==AIR_VECTOR_RM_MEMORY||!rm_reg)&&
     (rm_op->kind!=ASSEMBLAIR_MEMORY||rm_op->memory.rip_symbol[0]||!typed_memory(&rm_op->memory)||
      (e->family==AIR_PREFIX_EVEX&&rm_op->memory.disp_width==ASSEMBLAIR_DISP8)))return false;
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
static Operand lower_typed(const AssemblairOperand *src);
#include "x64_header_forms.inc"
static int typed_mask(const AssemblairInsn *i,AirIasX64Insn *out) {
  if(i->width || i->count>3 || i->mask.number || i->mask.zero || i->broadcast.count) return 0;
  Operand a[3];
  for(unsigned j=0;j<i->count;j++){
    const AssemblairOperand *p=&i->arg[i->count-1-j];
    if(p->kind==ASSEMBLAIR_MASK_REGISTER){if(p->gpr.number>7)return 0;}
    else if(p->kind==ASSEMBLAIR_REGISTER){if(p->gpr.number>15)return 0;}
    else if(p->kind==ASSEMBLAIR_MEMORY){if(!typed_memory(&p->memory))return 0;}
    else if(p->kind!=ASSEMBLAIR_IMMEDIATE)return 0;
    a[j]=lower_typed(p);
  }
  return encode_mask(i->vector_form,a,(int)i->count,out);
}
bool air_ias_x64_typed_shape(const AssemblairInsn *i){
  if(i&&i->opcode==ASSEMBLAIR_HEADER_INSN)return i->vector_form&&i->vector_form<=HEADER_N&&header_shape(header_forms+i->vector_form-1,i);
  if(i&&i->round_mode)return false;
  if(i&&i->opcode==ASSEMBLAIR_MASK_INSN)return typed_mask(i,NULL)!=0;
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
    case ASSEMBLAIR_REGISTER:o.kind=AIR_X64_OP_REG;o.n=(int)src->gpr.number;o.width=(int)src->gpr.width;break;
    case ASSEMBLAIR_MMX_REGISTER:o.kind=AIR_X64_OP_REG;o.n=(int)src->gpr.number;break;
    case ASSEMBLAIR_MASK_REGISTER:o.kind=AIR_X64_OP_MASK;o.n=(int)src->gpr.number;break;
    case ASSEMBLAIR_VECTOR:o.kind=AIR_X64_OP_REG;o.n=(int)src->vec.number;o.width=(int)src->vec.width;break;
    case ASSEMBLAIR_IMMEDIATE:o.kind=AIR_X64_OP_IMM;o.val=src->immediate;break;
    case ASSEMBLAIR_SYMBOL:
      o.kind=AIR_X64_OP_SYMBOL;o.val=(uint64_t)(int64_t)src->symbol.addend;o.plt=src->symbol.plt;
      memcpy(o.sym,src->symbol.name,sizeof o.sym);break;
    case ASSEMBLAIR_MEMORY:{
      const AssemblairMemory *m=&src->memory;
      o.kind=AIR_X64_OP_MEM;o.segment=m->segment;o.addr32=m->addr32;o.tpoff=m->tpoff;o.vector_index_width=m->vector_index_width;o.base=m->base;o.index=m->index;o.rip=m->rip_relative;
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
    case ASSEMBLAIR_HEADER_INSN:status=encode_header(&encoded,i);break;
    case ASSEMBLAIR_MASK_INSN:status=typed_mask(i,&encoded);break;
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
  unsigned reg=reg_is_dst?0:1,rm_idx=1-reg;
  const AirIasLegacyForm *end=legacy_forms+sizeof legacy_forms/sizeof *legacy_forms;
  for(const AirIasLegacyForm *f=first_scalar(name,width);
      f<end&&f->width==width&&!strcmp(f->name,name);++f){
    AirIasFields fields=f->fields;
    if(f->count!=2||f->operand_width[reg]||f->operand_width[rm_idx]||
       (f->shape[reg]!=AIR_OP_REG&&f->shape[reg]!=AIR_OP_R8H)||
       (f->shape[rm_idx]!=AIR_OP_RM&&f->shape[rm_idx]!=AIR_OP_RM8H)||
       fields.family!=AIR_PREFIX_LEGACY||fields.width!=width||fields.opcode!=opcode||
       fields.reg!=(int)reg||fields.rm!=(int)rm_idx||fields.map||fields.mandatory||
       fields.tail>=0||fields.group>=0||fields.add>=0||fields.imm>=0||fields.vvvv>=0)continue;
    Operand d={.kind=dh?AIR_X64_OP_HIGH8:AIR_X64_OP_REG,.n=(int)dst,.width=(int)width,.base=-1,.index=-1};
    Operand src_op={.kind=sh?AIR_X64_OP_HIGH8:AIR_X64_OP_REG,.n=(int)src,.width=(int)width,.base=-1,.index=-1};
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
    Operand d={.kind=AIR_X64_OP_REG,.n=(int)dst,.width=(int)width,.base=-1,.index=-1};
    Operand i={.kind=AIR_X64_OP_IMM,.val=(uint64_t)value,.base=-1,.index=-1};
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
  Operand a={.kind=AIR_X64_OP_SYMBOL,.base=-1,.index=-1,.val=(uint64_t)(int64_t)target->addend,
             .plt=target->plt};
  memcpy(a.sym,target->name,sizeof a.sym);
  AirIasX64Insn encoded={0};
  int status=encode_branch(&encoded,&a,branch,rex_w);
  if(!finish(status,&encoded))return 0;
  *out=encoded;
  return 1;
}
