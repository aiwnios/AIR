/* AT&T single-instruction text parser for Assemblair's GAS/IAS frontend.
 * All x86-64 encoding kernels and verified form tables live in x64_encode.c. */
#include "ias_x64.h"
#include "assemblair_ir.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef AirX64Operand Operand;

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
static int named(const char *p,const char *prefix,int min,int max) {
  unsigned n=0; size_t k=strlen(prefix);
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
  else if(at_suffix(p,"@GOTPCREL")){o->gotpcrel=1;p+=9;}
  else if(at_suffix(p,"@TPOFF")){o->tpoff=1;p+=6;}
  if(*p && ((*p!='+'&&*p!='-')||!num(p,&o->val)))return 0;
  return (int64_t)o->val>=INT32_MIN&&(int64_t)o->val<=INT32_MAX;
}
static int parse(char *s,Operand *o){
  o->base=o->index=-1;
  if(*s=='*'){o->indirect=1;s=trim(s+1);}
  if(*s=='$'){o->kind=AIR_X64_OP_IMM;return num(s+1,&o->val);}
  if(!strncmp(s,"%fs:",4)||!strncmp(s,"%gs:",4)){
    o->segment=s[1]=='f'?0x64:0x65;
    s=trim(s+4);
    if(!*s)return 0;
  }
  if(*s=='%'&&!o->segment){
    int mm=named(s+1,"mm",0,7);
    if(mm>=0){o->kind=AIR_X64_OP_MMX;o->n=mm;return 1;}
    int k=named(s+1,"k",0,7);
    if(k>=0){o->kind=AIR_X64_OP_MASK;o->n=k;return 1;}
    if(!strcmp(s,"%st")||!strcmp(s,"%st(0)")){o->kind=AIR_X64_OP_ST;return 1;}
    if(!strcmp(s,"%st(1)")){o->kind=AIR_X64_OP_ST;o->n=1;return 1;}
    if(s[1]&&s[2]=='h'&&!s[3]){
      const char *names="acdb", *h=strchr(names,s[1]);
      if(h){o->kind=AIR_X64_OP_HIGH8;o->n=(int)(h-names)+4;o->width=1;return 1;}
    }
    o->kind=AIR_X64_OP_REG;o->n=reg(s,&o->width);return o->n>=0;
  }
  char *p=strchr(s,'(');
  if(!p){
    if(o->segment){
      o->kind=AIR_X64_OP_MEM;
      return num(s,&o->val)||(symbol(s,o)&&!o->plt&&!o->gotpcrel);
    }
    o->kind=AIR_X64_OP_SYMBOL;return symbol(s,o)&&!o->tpoff&&!o->gotpcrel;
  }
  *p++=0;
  if(*s&&!num(trim(s),&o->val)&&!symbol(s,o))return 0;
  char *e=strchr(p,')');if(!e||e[1])return 0;*e=0;
  char *ix=strchr(p,','); if(ix)*ix++=0;
  p=trim(p);int w;
  if(!strcmp(p,"%rip")||(!strcmp(p,"%eip"))){
    if(ix||o->plt||o->tpoff)return 0;
    o->rip=1;o->addr32=p[1]=='e';
  } else if(*p){
    if((o->base=reg(p,&w))<0||(w!=8&&w!=4))return 0;
    o->addr32=w==4;
  }
  if(o->plt||(o->tpoff&&!o->segment)||(o->gotpcrel&&!o->rip))return 0; /* @PLT is branch-only. */
  if(ix){
    char *sc=strchr(ix,',');if(sc)*sc++=0;
    ix=trim(ix);
    unsigned vi=0,vw=0;
    if(*ix=='%'&&air_ias_x64_vector_register(ix+1,false,&vi,&vw)){o->index=(int)vi;o->vector_index_width=(unsigned char)vw;}
    else {
      if((o->index=reg(ix,&w))<0||(w!=8&&w!=4)||o->index==4)return 0;
      if(o->base>=0&&o->addr32!=(w==4))return 0;
      o->addr32=w==4;
    }
    if(sc){uint64_t v;if(!num(trim(sc),&v)||(v!=1&&v!=2&&v!=4&&v!=8))return 0;
      o->shift=v==8?3:v==4?2:v==2?1:0;}
  }
  if(!o->rip&&o->base<0&&o->index<0)return 0;
  o->kind=AIR_X64_OP_MEM;
  if(o->addr32&&o->val<=UINT32_MAX)o->val=(uint64_t)(int64_t)(int32_t)o->val;
  return (int64_t)o->val>=INT32_MIN&&((int64_t)o->val<=INT32_MAX||
      (o->addr32&&o->val<=UINT32_MAX));
}

/* A GNU mnemonic segment prefix (fs movq ...) and an operand override
 * have exactly the same memory semantics, including address-size rules.
 * Normalize before parsing so neither path can lose the segment. */
static bool parse_with_segment(char *text,Operand *out,unsigned seg){
  if(!seg)return parse(text,out);
  char *payload=text;
  bool indirect=*payload=='*';
  if(indirect)payload=trim(payload+1);
  if(*payload=='$'||(*payload=='%'&&!strchr(payload,':')))return parse(text,out);
  if(strchr(payload,':'))return false; /* explicit second selector */
  char token[1030];
  size_t len=strlen(payload);
  if(len+6>sizeof token)return false;
  size_t n=0;if(indirect)token[n++]='*';
  token[n++]='%';token[n++]=seg==0x64?'f':'g';token[n++]='s';token[n++]=':';
  memcpy(token+n,payload,len+1);
  return parse(token,out);
}

/* Only the verified mnemonic path uses vector parsing and four operands.
 * Keep YMM out of the legacy integer/SSE register classifier. */
static bool vector_att_operand(char *text,AssemblairOperand *arg,unsigned *width,unsigned seg){
  if(*text=='%'&&air_ias_x64_vector_register(text+1,false,&arg->vec.number,&arg->vec.width)){
    arg->kind=ASSEMBLAIR_VECTOR;
    if(!*width)*width=arg->vec.width;
    return true;
  }
  Operand a={0};
  if(!parse_with_segment(text,&a,seg)||a.indirect||a.gotpcrel)return false;
  if(a.kind==AIR_X64_OP_MMX){*arg=(AssemblairOperand){.kind=ASSEMBLAIR_MMX_REGISTER,.gpr={(unsigned)a.n,0}};return true;}
  if(a.kind==AIR_X64_OP_MASK){
    *arg=(AssemblairOperand){.kind=ASSEMBLAIR_MASK_REGISTER,.gpr={(unsigned)a.n,0}};
    return true;
  }
  if(a.sym[0]&&a.kind!=AIR_X64_OP_MEM)return false;
  if(a.kind==AIR_X64_OP_IMM){arg->kind=ASSEMBLAIR_IMMEDIATE;arg->immediate=a.val;return true;}
  if(a.kind==AIR_X64_OP_REG){
    *arg=(AssemblairOperand){.kind=ASSEMBLAIR_REGISTER,.gpr={(unsigned)a.n,(unsigned)a.width}};
    return true;
  }
  if(a.kind!=AIR_X64_OP_MEM)return false;
  arg->kind=ASSEMBLAIR_MEMORY;
  arg->memory=(AssemblairMemory){.base=a.base,.index=a.index,.scale=1u<<a.shift,
      .displacement=a.addr32?(int32_t)a.val:(int64_t)a.val,.segment=a.segment,.addr32=a.addr32,.tpoff=a.tpoff,.rip_relative=a.rip,.based_symbol=(!a.rip&&a.sym[0]),.vector_index_width=a.vector_index_width};
  if(a.sym[0])memcpy(arg->memory.rip_symbol,a.sym,sizeof a.sym);
  return true;
}

static int encode_line(const char *insn,AirIasX64Insn *out,int catalog){
  if(!insn||!out)return -1;
  char buf[1024];size_t len=strlen(insn);if(len>=sizeof buf)return 0;
  memcpy(buf,insn,len+1);char *m=trim(buf),*p=m;while(*p&&!isspace((unsigned char)*p))p++;
  if(!*m)return -1;
  bool address32=false;
  unsigned seg=0;
  if(*p)*p++=0;
  p=trim(p);
  while(!strcmp(m,"addr32")||!strcmp(m,"fs")||!strcmp(m,"gs")){
    if(*m=='a'){if(address32)return 0;address32=true;}
    else {if(seg)return 0;seg=*m=='f'?0x64:0x65;}
    m=p;
    while(*p&&!isspace((unsigned char)*p))++p;
    if(*p)*p++=0;
    p=trim(p);
  }
  memset(out,0,sizeof *out);
  int pref=air_x64_encode_prefix_string(m,p,out);
  if(pref>=0)return (seg||address32)?0:pref;
  if(catalog&&!air_x64_header_form(m,false))return 0;
  bool vex=catalog||air_ias_x64_vector_form(m,0,false)!=0;
  unsigned rounding=0;
  char *tokens[4];
  Operand a[3]={{0}};int n=0;
  if(*p)for(;;){
    char *start=p;int depth=0;
    while(*p){if(*p==','&&!depth)break;if(*p=='(')depth++;if(*p==')'&&--depth<0)return -1;p++;}
    int more=*p!=0;if(more)*p++=0;
    unsigned round=catalog?air_x64_round_mode(trim(start)):0;
    if(round){
      if(rounding||!more || n>1 || (n==1 && tokens[0][0]!='$' &&
          strncmp(m,"vcvtsi2",7) && strncmp(m,"vcvtusi2",8)))return -1;
      if(!n && *trim(p)=='$')return -1;
      rounding=round;continue;
    }
    if(depth||!*trim(start)||n==(vex?4:3))return -1;
    if(vex)tokens[n]=trim(start);
    else if(!parse_with_segment(trim(start),a+n,seg))return 0;
    else if(address32&&a[n].kind==AIR_X64_OP_MEM){
      if(!a[n].addr32&&(a[n].base>=0||a[n].index>=0||a[n].rip))return 0;
      a[n].addr32=1;
      if(a[n].val<=UINT32_MAX)a[n].val=(uint64_t)(int64_t)(int32_t)a[n].val;
    }
    ++n;
    if(!more)break;
  }
  if(vex){
    AssemblairInsn i={.opcode=ASSEMBLAIR_VECTOR_INSN,.count=(unsigned)n};
    for(int k=0;k<n;++k)
      if(!air_ias_x64_vector_decorate(tokens[n-1-k],true,(unsigned)k,&i)||
         !vector_att_operand(tokens[n-1-k],&i.arg[k],&i.width,seg))return 0;
    if(address32||seg){
      bool found=false;
      for(int k=0;k<n;++k)if(i.arg[k].kind==ASSEMBLAIR_MEMORY){
        AssemblairMemory *mem=&i.arg[k].memory;
        if(address32&&!mem->addr32&&(mem->base>=0||mem->index>=0||mem->rip_relative))return 0;
        if(address32)mem->addr32=true;
        if(mem->addr32&&mem->displacement>=0&&(uint64_t)mem->displacement<=UINT32_MAX)mem->displacement=(int32_t)mem->displacement;
        found=true;
      }
      if(!found)return 0;
    }
    if(catalog){
      i.opcode=ASSEMBLAIR_HEADER_INSN;i.round_mode=rounding;
      i.vector_form=air_x64_select_header_form(m,false,&i);
    }else i.vector_form=air_ias_x64_select_vector_form(m,false,&i);
    return air_ias_x64_encode_typed(&i,out);
  }
  if(address32||seg){
    bool found=false;
    for(int k=0;k<n;++k)found|=a[k].kind==AIR_X64_OP_MEM;
    if(!found)return 0;
  }
  return air_x64_encode_text_ops(m,a,n,out);
}

/* Implicit source segment of the already admitted MOVS/LODS string forms.
 * The destination remains ES. Never turn a source override into an override
 * of STOS or SCAS (whose destination segment cannot be changed). */
static int segmented_string(const char *insn,AirIasX64Insn *out){
  char buf[128];if(strlen(insn)>=sizeof buf)return -1;
  strcpy(buf,insn);char *s=trim(buf);unsigned seg=0,addr=0,rep=0;
  for(;;){
    char *end=s;while(*end&&!isspace((unsigned char)*end))++end;
    char c=*end;*end=0;
    unsigned *field=NULL,value=0;
    if(!strcmp(s,"fs")||!strcmp(s,"gs")){field=&seg;value=*s=='f'?0x64:0x65;}
    else if(!strcmp(s,"addr32")){field=&addr;value=0x67;}
    else if(!strcmp(s,"rep")){field=&rep;value=0xf3;}
    if(!field){*end=c;break;}
    if(*field)return 0;
    *field=value;s=c?trim(end+1):end;
  }
  char *args=s;while(*args&&!isspace((unsigned char)*args))++args;
  if(*args){
    *args++=0;
    if(strcmp(s,"movsb")&&strcmp(s,"movsw")&&strcmp(s,"movsl")&&strcmp(s,"movsq")&&strcmp(s,"lodsb"))return -1;
    args=trim(args);
    /* With explicit string operands, the architecture fixes the address
       registers. Accept exactly the implied source/destination pair. */
    char *comma=strchr(args,',');char *dest=NULL;
    if(comma){*comma=0;dest=trim(comma+1);}
    if(!strncmp(args,"%fs:",4)||!strncmp(args,"%gs:",4)){
      if(seg)return 0;
      seg=args[1]=='f'?0x64:0x65;args=trim(args+4);
    }
    if(!seg)return -1;
    bool a32=!strcmp(args,"(%esi)");
    if(!a32&&strcmp(args,"(%rsi)"))return 0;
    if(addr&&!a32)return 0;
    if(a32)addr=0x67;
    if(!strncmp(s,"movs",4)){
      if(!dest)return 0;
      if(!strncmp(dest,"%es:",4))dest+=4;
      if(strcmp(dest,a32?"(%edi)":"(%rdi)"))return 0;
    }else if(!strcmp(s,"lodsb")){
      if(dest&&strcmp(dest,"%al"))return 0;
    }else return 0;
  }
  if(!seg)return -1;
  if(strcmp(s,"movsb")&&strcmp(s,"movsw")&&strcmp(s,"movsl")&&strcmp(s,"movsq")&&strcmp(s,"lodsb"))return -1;
  if(encode_line(s,out,0)!=1||out->size+3>sizeof out->bytes)return 0;
  unsigned n=1+(addr!=0)+(rep!=0),j=0,p=air_x64_legacy_prefix_count(out);
  memmove(out->bytes+n,out->bytes,out->size);
  out->bytes[j++]=(unsigned char)seg;
  if(addr)out->bytes[j++]=(unsigned char)addr;
  if(p){memmove(out->bytes+j,out->bytes+n,p);j+=p;}
  if(rep)out->bytes[j++]=(unsigned char)rep;
  out->size+=n;
  return 1;
}
static int encode_unlocked(const char *insn,AirIasX64Insn *out) {
  if(!insn||!out)return -1;
  if(!strncmp(insn,"fs ",3)||!strncmp(insn,"gs ",3)||!strncmp(insn,"addr32 ",7)||!strncmp(insn,"rep ",4)||!strncmp(insn,"movs",4)||!strncmp(insn,"lodsb",5)){
    int str=segmented_string(insn,out);
    if(str>=0)return str;
  }
  int rc=encode_line(insn,out,0);
  if(rc==1){
    /* A sparse legacy EVEX catalog must not silently require AVX-512 to
       execute an ordinary AVX/AVX2 form. */
    if(out->bytes[air_x64_legacy_prefix_count(out)]==0x62){
      AirIasX64Insn alt={0};
      if(encode_line(insn,&alt,1)==1&&(alt.bytes[air_x64_legacy_prefix_count(&alt)]==0xc4||alt.bytes[air_x64_legacy_prefix_count(&alt)]==0xc5))*out=alt;
    }
    return 1;
  }
  /* Retain established instruction/diagnostic policy before considering
   * additional independently described intrinsic forms. */
  return encode_line(insn,out,1)==1?1:rc;
}

/* Prefix order for the full IAS matches GAS: segment, address/operand
 * overrides, LOCK, then REX and opcode. Do not admit LOCK on a register
 * destination, read-only operation, or an instruction with implicit lock. */
int air_ias_x64_encode(const char *insn,AirIasX64Insn *out){
  if(!insn||!out)return -1;
  if(strncmp(insn,"lock ",5)&&strncmp(insn,"fs ",3)&&strncmp(insn,"gs ",3)&&strncmp(insn,"addr32 ",7)
     &&strncmp(insn,"lock\t",5)&&strncmp(insn,"fs\t",3)&&strncmp(insn,"gs\t",3)&&strncmp(insn,"addr32\t",7))
    return encode_unlocked(insn,out);
  bool lock=false,seg=false;
  unsigned npre=0;
  char buf[1024];
  const char *body=insn;
  /* Strip LOCK from the prefix sequence, retaining other prefixes for the
     ordinary operand parser. A repeated LOCK is not one instruction. */
  for(;;){
    const char *end=body;while(*end&&!isspace((unsigned char)*end))++end;
    size_t n=(size_t)(end-body);
    bool islock=n==4&&!strncmp(body,"lock",4);
    bool isseg=n==2&&(!strncmp(body,"fs",2)||!strncmp(body,"gs",2));
    bool addr=n==6&&!strncmp(body,"addr32",6);
    if(!(islock||isseg||addr))break;
    if(islock){if(lock)return 0;lock=true;}
    else {
      if(isseg)seg=true;
      if(npre+n+1>=sizeof buf)return 0;
      memcpy(buf+npre,body,n);npre+=(unsigned)n;buf[npre++]=' ';
    }
    body=end;while(isspace((unsigned char)*body))++body;
  }
  if(!lock)return encode_unlocked(insn,out);
  const char *end=body;while(*end&&!isspace((unsigned char)*end))++end;
  static const char *const lockable[]={"add","adc","and","btc","btr","bts","cmpxchg","cmpxchg8b","cmpxchg16b",
      "dec","inc","neg","not","or","sbb","sub","xor","xadd","xchg"};
  size_t n=(size_t)(end-body);bool valid=false;
  for(unsigned j=0;j<sizeof lockable/sizeof *lockable;++j){
    size_t k=strlen(lockable[j]);
    if((n==k||(n==k+1&&strchr("bwlq",body[k])))&&!strncmp(body,lockable[j],k)){valid=true;break;}
  }
  const char *dest=end;
  int depth=0;
  for(const char *p=end;*p;++p){
    if(*p=='(')++depth;
    else if(*p==')')--depth;
    else if(*p==','&&!depth)dest=p+1;
  }
  while(isspace((unsigned char)*dest))++dest;
  bool memdest=!strncmp(dest,"%fs:",4)||!strncmp(dest,"%gs:",4)||
      (seg&&(*dest!='%'&&*dest!='$'));
  if(!valid||!memdest||strlen(body)>=sizeof buf-npre)return 0;
  strcpy(buf+npre,body);
  if(encode_unlocked(buf,out)!=1||out->size>=sizeof out->bytes||
      (out->bytes[0]!=0x64&&out->bytes[0]!=0x65))return 0;
  unsigned p=air_x64_legacy_prefix_count(out);
  memmove(out->bytes+p+1,out->bytes+p,out->size-p);
  out->bytes[p]=0xf0;++out->size;
  if(out->fixup_kind)++out->reloc_offset;
  return 1;
}
