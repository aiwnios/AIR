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
  if(*p && ((*p!='+'&&*p!='-')||!num(p,&o->val)))return 0;
  return (int64_t)o->val>=INT32_MIN&&(int64_t)o->val<=INT32_MAX;
}
static int parse(char *s,Operand *o){
  o->base=o->index=-1;
  if(*s=='*'){o->indirect=1;s=trim(s+1);}
  if(*s=='$'){o->kind=AIR_X64_OP_IMM;return num(s+1,&o->val);}
  if(*s=='%'){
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
  if(!p){o->kind=AIR_X64_OP_SYMBOL;return symbol(s,o);}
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
    ix=trim(ix);
    unsigned vi=0,vw=0;
    if(*ix=='%'&&air_ias_x64_vector_register(ix+1,false,&vi,&vw)){o->index=(int)vi;o->vector_index_width=(unsigned char)vw;}
    else if((o->index=reg(ix,&w))<0||w!=8||o->index==4)return 0;
    if(sc){uint64_t v;if(!num(trim(sc),&v)||(v!=1&&v!=2&&v!=4&&v!=8))return 0;
      o->shift=v==8?3:v==4?2:v==2?1:0;}
  }
  if(!o->rip&&o->base<0&&o->index<0)return 0;
  o->kind=AIR_X64_OP_MEM;return (int64_t)o->val>=INT32_MIN&&(int64_t)o->val<=INT32_MAX;
}

/* Only the verified mnemonic path uses vector parsing and four operands.
 * Keep YMM out of the legacy integer/SSE register classifier. */
static bool vector_att_operand(char *text,AssemblairOperand *arg,unsigned *width){
  if(*text=='%'&&air_ias_x64_vector_register(text+1,false,&arg->vec.number,&arg->vec.width)){
    arg->kind=ASSEMBLAIR_VECTOR;
    if(!*width)*width=arg->vec.width;
    return true;
  }
  Operand a={0};
  if(!parse(text,&a)||a.indirect)return false;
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
      .displacement=(int64_t)a.val,.rip_relative=a.rip,.based_symbol=(!a.rip&&a.sym[0]),.vector_index_width=a.vector_index_width};
  if(a.sym[0])memcpy(arg->memory.rip_symbol,a.sym,sizeof a.sym);
  return true;
}

static int encode_line(const char *insn,AirIasX64Insn *out,int catalog){
  if(!insn||!out)return -1;
  char buf[1024];size_t len=strlen(insn);if(len>=sizeof buf)return 0;
  memcpy(buf,insn,len+1);char *m=trim(buf),*p=m;while(*p&&!isspace((unsigned char)*p))p++;
  if(!*m)return -1;
  if(*p)*p++=0;
  p=trim(p);
  memset(out,0,sizeof *out);
  int pref=air_x64_encode_prefix_string(m,p,out);
  if(pref>=0)return pref;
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
    else if(!parse(trim(start),a+n))return 0;
    ++n;
    if(!more)break;
  }
  if(vex){
    AssemblairInsn i={.opcode=ASSEMBLAIR_VECTOR_INSN,.count=(unsigned)n};
    for(int k=0;k<n;++k)
      if(!air_ias_x64_vector_decorate(tokens[n-1-k],true,(unsigned)k,&i)||
         !vector_att_operand(tokens[n-1-k],&i.arg[k],&i.width))return 0;
    if(catalog){
      i.opcode=ASSEMBLAIR_HEADER_INSN;i.round_mode=rounding;
      i.vector_form=air_x64_select_header_form(m,false,&i);
    }else i.vector_form=air_ias_x64_select_vector_form(m,false,&i);
    return air_ias_x64_encode_typed(&i,out);
  }
  return air_x64_encode_text_ops(m,a,n,out);
}

int air_ias_x64_encode(const char *insn,AirIasX64Insn *out) {
  int rc=encode_line(insn,out,0);
  if(rc==1){
    /* A sparse legacy EVEX catalog must not silently require AVX-512 to
       execute an ordinary AVX/AVX2 form. */
    if(out->bytes[0]==0x62){
      AirIasX64Insn alt={0};
      if(encode_line(insn,&alt,1)==1&&(alt.bytes[0]==0xc4||alt.bytes[0]==0xc5))*out=alt;
    }
    return 1;
  }
  /* Retain established instruction/diagnostic policy before considering
   * additional independently described intrinsic forms. */
  return encode_line(insn,out,1)==1?1:rc;
}
