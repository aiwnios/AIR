/* AIR already encodes ordinary CIR instruction streams. These routines handle
 * the residual textual AT&T instructions in helpers and assembly fragments. */
#include "ias_x64.h"
#include <ctype.h>
#include <elf.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  enum { OTHER, REG, MEM, IMM, SYMBOL, ST, HIGH8 } kind;
  int n, width, base, index, shift, rip, plt, indirect;
  uint64_t val;
  char sym[256];
} Operand;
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
  if(!strncmp(p,"@PLT",4)){o->plt=1;p+=4;}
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
static void put(AirIasX64Insn *o,uint64_t x,unsigned n){
  while(n--){if(o->size<sizeof o->bytes)o->bytes[o->size]=(unsigned char)x;o->size++;x>>=8;}
}
static void fix(AirIasX64Insn *o,const Operand *a,int type){
  o->reloc_type=type;o->reloc_offset=o->size;strcpy(o->symbol,a->sym);o->addend=(int64_t)a->val;
}
/* Defer PC bias until trailing immediates have been emitted: RIP refers to
 * the end of the whole instruction, not the end of the displacement. */
static void modrm(AirIasX64Insn *o,const Operand *a,int r) {
  r=(r&7)<<3;
  if(a->kind==REG){put(o,0xc0|r|(a->n&7),1);return;}
  if(a->rip){put(o,r|5,1);if(*a->sym)fix(o,a,R_X86_64_PC32);put(o,*a->sym?0:a->val,4);return;}
  int b=a->base<0?5:a->base&7, use_sib=a->index>=0||a->base<0||b==4;
  /* A symbolic displacement must reserve disp32 even if a later .set
   * resolves to a small absolute number. This keeps layout stable. */
  int d=(*a->sym||a->base<0)?4:(!a->val&&b!=5)?0:(int64_t)a->val>=-128&&(int64_t)a->val<=127?1:4;
  int mod=a->base<0?0:d==4?2:d;
  put(o,(mod<<6)|r|(use_sib?4:b),1);
  if(use_sib)put(o,(a->shift<<6)|((a->index<0?4:(a->index&7))<<3)|b,1);
  if(*a->sym)fix(o,a,R_X86_64_32S);
  put(o,*a->sym?0:a->val,(unsigned)d);
}
static void prefix(AirIasX64Insn *o,int width,int mandatory,int r,const Operand *a,int force){
  if(mandatory)put(o,mandatory,1);else if(width==2)put(o,0x66,1);
  int b=a->kind==REG?a->n:a->base;
  int rex=0x40+(width==8?8:0)+(r>=8?4:0)+(a->index>=8?2:0)+(b>=8?1:0);
  if(rex!=0x40||force)put(o,rex,1);
}
static int rm(const Operand *a,int w){return a->kind==MEM||(a->kind==REG&&a->width==w);}
static int byte_rex(const Operand *a){return a->kind==REG&&a->width==1&&a->n>=4;}
static int opwidth(char *m,const char *name,int def) {
  size_t n=strlen(name);if(strncmp(m,name,n))return 0;if(!m[n])return def;
  if(m[n+1])return 0;
  return m[n]=='b'?1:m[n]=='w'?2:m[n]=='l'?4:m[n]=='q'?8:0;
}
static int fits(uint64_t u,int w){
  if(w==8)return 1;
  uint64_t mask=(UINT64_C(1)<<(w*8))-1;
  return u<=mask||u>=(~(mask>>1));
}
static int cc(const char *s){
  static const char *const codes[]={"o","no","b","ae","e","ne","be","a","s","ns","p","np","l","ge","le","g"};
  for(int i=0;i<16;i++)if(!strcmp(s,codes[i]))return i;
  static const char *const alias[]={"c","nae","nb","nc","z","nz","na","nbe","pe","po","nge","nl","ng","nle"};
  static const char map[]={2,2,3,3,4,5,6,7,10,11,12,13,14,15};
  for(unsigned i=0;i<sizeof map;i++)if(!strcmp(s,alias[i]))return map[i];
  return -1;
}
static int encode(char *m,Operand *a,int n,AirIasX64Insn *o){
  static const struct {const char *name;unsigned op,sz;} simple[]={
    {"ret",0xc3,1},{"retq",0xc3,1},{"leave",0xc9,1},{"nop",0x90,1},{"pause",0x90f3,2},
    {"ud2",0x0b0f,2},{"endbr64",0xfa1e0ff3,4},{"cld",0xfc,1},{"std",0xfd,1},
    {"pushfq",0x9c,1},{"popfq",0x9d,1},{"cltq",0x9848,2},{"cqto",0x9948,2},{"cltd",0x99,1},
    {"scasb",0xae,1},{"lodsb",0xac,1},{"stosb",0xaa,1},
    {"movsb",0xa4,1},{"movsw",0xa566,2},{"movsl",0xa5,1},{"movsq",0xa548,2},
    {"fldz",0xeed9,2},{"fld1",0xe8d9,2},{"fchs",0xe0d9,2},{"faddp",0xc1de,2},
    {"fmulp",0xc9de,2},{"fsubrp",0xe9de,2},{"fdivrp",0xf9de,2}};
  if(!n){
    for(unsigned i=0;i<sizeof simple/sizeof *simple;i++){
      if(!strcmp(m,simple[i].name)){put(o,simple[i].op,simple[i].sz);return 1;}
    }
    return 0;
  }
  Operand *b=a+1;int w,k,def=n>=2&&b->kind==REG?b->width:a->kind==REG?a->width:0;
  if(n==1&&(!strcmp(m,"call")||!strcmp(m,"callq")||!strcmp(m,"jmp")||!strcmp(m,"jmpq")||(*m=='j'&&cc(m+1)>=0))){
    int call=*m=='c',jump=!strncmp(m,"jmp",3);
    if(a->indirect){if((!call&&!jump)||!rm(a,8))return 0;
      prefix(o,0,0,0,a,0);put(o,0xff,1);modrm(o,a,call?2:4);return 1;}
    if(a->kind!=SYMBOL)return 0;
    if(!a->plt&&!strcmp(a->sym,".")){
      int64_t delta=(int64_t)a->val;
      if(!call&&delta-2>=-128&&delta-2<=127){
        put(o,jump?0xeb:0x70+cc(m+1),1);put(o,(uint64_t)(delta-2),1);return 1;
      }
      int length=call||jump?5:6;
      if(delta-length<INT32_MIN)return 0;
      if(length==5)put(o,call?0xe8:0xe9,1);
      else {put(o,0x0f,1);put(o,0x80+cc(m+1),1);}
      put(o,(uint64_t)(delta-length),4);return 1;
    }
    if(call||jump)put(o,call?0xe8:0xe9,1);
    else {put(o,0x0f,1);put(o,0x80+cc(m+1),1);}
    fix(o,a,R_X86_64_PLT32);put(o,0,4);return 1;
  }
  for(int i=0;i<n;i++)if(a[i].indirect)return 0;
  if(n==1&&(!strncmp(m,"set",3))&&(k=cc(m+3))>=0&&rm(a,1)){
    prefix(o,0,0,0,a,byte_rex(a));put(o,0x0f,1);put(o,0x90+k,1);modrm(o,a,0);return 1;}
  if(n==1&&(opwidth(m,"push",8)==8||opwidth(m,"pop",8)==8)&&rm(a,8)){
    int push=m[1]=='u';prefix(o,0,0,0,a,0);
    if(a->kind==REG)put(o,(push?0x50:0x58)+(a->n&7),1);
    else {put(o,push?0xff:0x8f,1);modrm(o,a,push?6:0);}return 1;
  }
  static const struct {const char *m;int op,group;} fp[]={
    {"fldt",0xdb,5},{"flds",0xd9,0},{"fldl",0xdd,0},{"fstpt",0xdb,7},
    {"fstps",0xd9,3},{"fstpl",0xdd,3},{"fildq",0xdf,5},{"fistpq",0xdf,7},
    {"fldcw",0xd9,5},{"fnstcw",0xd9,7}};
  if(n==1&&a->kind==MEM)for(unsigned i=0;i<sizeof fp/sizeof *fp;i++)if(!strcmp(m,fp[i].m)){
    prefix(o,0,0,0,a,0);put(o,fp[i].op,1);modrm(o,a,fp[i].group);return 1;}
  if(n==1&&!strcmp(m,"fstp")&&a->kind==ST){put(o,0xdd,1);put(o,0xd8+a->n,1);return 1;}
  if(n==2&&a->kind==ST&&b->kind==ST){
    if(!strcmp(m,"fucomip")&&!b->n){put(o,0xdf,1);put(o,0xe8+a->n,1);return 1;}
    if(!a->n&&b->n==1)for(unsigned i=0;i<sizeof simple/sizeof *simple;i++)
      if(!strcmp(m,simple[i].name)&&(!strcmp(m,"faddp")||!strcmp(m,"fmulp")||!strcmp(m,"fsubrp")||!strcmp(m,"fdivrp"))){
        put(o,simple[i].op,2);return 1;}
    return 0;
  }
  if(n==2&&(!strcmp(m,"movsd")||!strcmp(m,"movss")||!strcmp(m,"movaps")||!strcmp(m,"movups"))){
    int store=a->kind==REG&&b->kind==MEM;Operand *x=store?a:b,*y=store?b:a;
    if(x->kind!=REG||x->width!=16||!rm(y,16))return 0;
    int pre=!strcmp(m,"movsd")?0xf2:!strcmp(m,"movss")?0xf3:0;
    prefix(o,0,pre,x->n,y,0);put(o,0x0f,1);put(o,(!strcmp(m,"movaps")?0x28:0x10)+store,1);modrm(o,y,x->n);return 1;
  }
  static const struct {const char *m;int sw,dw,op;} ext[]={
    {"movzbl",1,4,0xb6},{"movzbq",1,8,0xb6},{"movzwl",2,4,0xb7},{"movzwq",2,8,0xb7},
    {"movsbl",1,4,0xbe},{"movsbq",1,8,0xbe},{"movswl",2,4,0xbf},{"movswq",2,8,0xbf},{"movslq",4,8,0x63}};
  if(n==2)for(unsigned i=0;i<sizeof ext/sizeof *ext;i++)if(!strcmp(m,ext[i].m)){
    if(!rm(a,ext[i].sw)||b->kind!=REG||b->width!=ext[i].dw)return 0;
    prefix(o,ext[i].dw,0,b->n,a,byte_rex(a));if(ext[i].op!=0x63)put(o,0x0f,1);
    put(o,ext[i].op,1);modrm(o,a,b->n);return 1;
  }
  if(n==2&&(w=opwidth(m,"lea",def))>=2&&w<=8&&a->kind==MEM&&b->kind==REG&&b->width==w){
    prefix(o,w,0,b->n,a,0);put(o,0x8d,1);modrm(o,a,b->n);return 1;}
  if(n==2&&(!strcmp(m,"movabs")||!strcmp(m,"movabsq"))&&a->kind==IMM&&b->kind==REG&&b->width==8){
    prefix(o,8,0,0,b,0);put(o,0xb8+(b->n&7),1);put(o,a->val,8);return 1;}
  if(n==2&&(w=opwidth(m,"mov",def))&&w<=8&&rm(b,w)){
    if(a->kind==IMM&&fits(a->val,w)){
      int s32=(uint64_t)(int64_t)(int32_t)a->val==a->val;
      prefix(o,w,0,0,b,byte_rex(b));if(b->kind==REG&&(w<8||!s32)){
        put(o,(w==1?0xb0:0xb8)+(b->n&7),1);put(o,a->val,w);}
      else{if(w==8&&!s32)return 0;put(o,w==1?0xc6:0xc7,1);modrm(o,b,0);put(o,a->val,w==8?4:w);}return 1;}
    if(rm(a,w)&&(a->kind==REG||b->kind==REG)){
      int load=a->kind==MEM;Operand *r=load?b:a,*v=load?a:b;
      prefix(o,w,0,r->n,v,byte_rex(r)||byte_rex(v));put(o,0x88+(w!=1)+2*load,1);modrm(o,v,r->n);return 1;}
  }
  if(n==2&&(w=opwidth(m,"xchg",a->kind==HIGH8||b->kind==HIGH8?1:def))&&w<=8){
    /* 90+rd exchanges with the accumulator, except EAX/EAX: 0x90 would
     * lose the required zero-extension of the exchanged 32-bit value. */
    if(w!=1&&a->kind==REG&&b->kind==REG&&a->width==w&&b->width==w&&
       (!a->n||!b->n)&&(w!=4||a->n||b->n)){
      Operand *r=a->n?a:b;
      prefix(o,w==8&&!r->n?0:w,0,0,r,0);
      put(o,0x90+(r->n&7),1);return 1;
    }
    Operand lhs=*a,rhs=*b;
    int high=lhs.kind==HIGH8||rhs.kind==HIGH8;
    if(lhs.kind==HIGH8)lhs.kind=REG;
    if(rhs.kind==HIGH8)rhs.kind=REG;
    Operand *r=lhs.kind==MEM?&rhs:&lhs,*v=lhs.kind==MEM?&lhs:&rhs;
    if(r->kind!=REG||r->width!=w||!rm(v,w))return 0;
    /* AH/CH/DH/BH and SPL/BPL/SIL/DIL share encodings. Check REX before
     * converting either operand to its common ModR/M representation. */
    int force=byte_rex(a)||byte_rex(b);
    if(high&&(force||r->n>=8||(v->kind==REG?v->n:v->base)>=8||v->index>=8))return 0;
    prefix(o,w,0,r->n,v,force);put(o,w==1?0x86:0x87,1);modrm(o,v,r->n);return 1;
  }
  static const char *const alu[]={"add","or","adc","sbb","and","sub","xor","cmp","test"};
  if(n==2)for(int g=0;g<9;g++)if((w=opwidth(m,alu[g],def))&&w<=8&&rm(b,w)){
    if(a->kind==IMM){
      int iw=w==8?4:w;
      if(w==8&&(uint64_t)(int64_t)(int32_t)a->val!=a->val)return 0;
      if(!fits(a->val,iw))return 0;
      int small=w!=1&&g!=8&&(uint64_t)(int64_t)(int8_t)a->val==(w==8?a->val:(uint64_t)(int64_t)(w==4?(int32_t)a->val:(int16_t)a->val));
      prefix(o,w,0,0,b,byte_rex(b));
      if(!small&&b->kind==REG&&b->n==0){put(o,(g==8?0xa8:4+g*8)+(w!=1),1);}
      else {put(o,g==8?(w==1?0xf6:0xf7):(w==1?0x80:small?0x83:0x81),1);modrm(o,b,g==8?0:g);}
      put(o,a->val,small?1:iw);return 1;
    }
    if(!rm(a,w)||(a->kind==MEM&&b->kind==MEM))return 0;
    int load=a->kind==MEM;Operand *r=load?b:a,*v=load?a:b;
    prefix(o,w,0,r->n,v,byte_rex(r)||byte_rex(v));
    put(o,(g==8?0x84:g*8+2*load)+(w!=1),1);modrm(o,v,r->n);return 1;
  }
  if(n==1&&((w=opwidth(m,"inc",def))||(w=opwidth(m,"dec",def)))&&w<=8&&rm(a,w)){
    prefix(o,w,0,0,a,byte_rex(a));put(o,w==1?0xfe:0xff,1);modrm(o,a,*m=='d');return 1;
  }
  static const char *const bitops[]={"bt","bts","btr","btc"};
  if(n==2)for(unsigned g=0;g<4;++g)if((w=opwidth(m,bitops[g],def))>=2&&w<=8&&rm(b,w)){
    if(a->kind==IMM&&fits(a->val,1)){
      prefix(o,w,0,0,b,0);put(o,0x0f,1);put(o,0xba,1);modrm(o,b,4+g);put(o,a->val,1);return 1;
    }
    if(a->kind==REG&&a->width==w){
      prefix(o,w,0,a->n,b,0);put(o,0x0f,1);put(o,0xa3+8*g,1);modrm(o,b,a->n);return 1;
    }
    return 0;
  }
  if(n==2&&((w=opwidth(m,"bsr",def))>=2||(w=opwidth(m,"bsf",def))>=2)&&w<=8&&
     b->kind==REG&&b->width==w&&rm(a,w)){
    prefix(o,w,0,b->n,a,0);put(o,0x0f,1);put(o,m[2]=='r'?0xbd:0xbc,1);modrm(o,a,b->n);return 1;
  }
  static const char *const unary[]={"not","neg","mul","imul","div","idiv"};
  if(n==1)for(int g=0;g<6;g++)if((w=opwidth(m,unary[g],def))&&w<=8&&rm(a,w)){
    prefix(o,w,0,0,a,byte_rex(a));put(o,w==1?0xf6:0xf7,1);modrm(o,a,g+2);return 1;}
  if(n==2&&(w=opwidth(m,"imul",def))>=2&&w<=8&&rm(a,w)&&b->kind==REG&&b->width==w){
    prefix(o,w,0,b->n,a,0);put(o,0x0f,1);put(o,0xaf,1);modrm(o,a,b->n);return 1;}
  static const char *const shifts[]={"rol","ror","rcl","rcr","shl","shr","sal","sar"};
  if(n==2)for(int g=0;g<8;g++)if((w=opwidth(m,shifts[g],def))&&w<=8&&rm(b,w)){
    int imm=a->kind==IMM&&a->val<256;
    if(!imm&&!(a->kind==REG&&a->width==1&&a->n==1))return 0;
    prefix(o,w,0,0,b,byte_rex(b));put(o,(imm?(a->val==1?0xd0:0xc0):0xd2)+(w!=1),1);modrm(o,b,g==6?4:g);
    if(imm&&a->val!=1)put(o,a->val,1);
    return 1;}
  if(n==3&&(w=opwidth(m,"shld",b->width))>=2&&w<=8&&a->kind==REG&&a->width==1&&a->n==1&&b->kind==REG&&b->width==w&&rm(a+2,w)){
    prefix(o,w,0,b->n,a+2,0);put(o,0x0f,1);put(o,0xa5,1);modrm(o,a+2,b->n);return 1;}
  return 0;
}
int air_ias_x64_encode(const char *insn,AirIasX64Insn *out){
  if(!insn||!out)return -1;
  char buf[1024];size_t len=strlen(insn);if(len>=sizeof buf)return 0;
  memcpy(buf,insn,len+1);char *m=trim(buf),*p=m;while(*p&&!isspace((unsigned char)*p))p++;
  if(!*m)return -1;
  if(*p)*p++=0;
  p=trim(p);
  memset(out,0,sizeof *out);
  if(!strcmp(m,"rep")||!strcmp(m,"repe")||!strcmp(m,"repz")||!strcmp(m,"repne")||!strcmp(m,"repnz")){
    /* GAS permits a standalone prefix (also used by literal asm fragments)
     * as well as a one-statement prefix with the implicit string operation. */
    put(out,(!strcmp(m,"repne")||!strcmp(m,"repnz"))?0xf2:0xf3,1);
    if(!*p)return 1;
    if(strcmp(p,"scasb")&&strcmp(p,"lodsb")&&strcmp(p,"stosb")&&strcmp(p,"movsb")&&
       strcmp(p,"movsw")&&strcmp(p,"movsl")&&strcmp(p,"movsq"))return 0;
    m=p;p+=strlen(p);
  }
  Operand a[3]={{0}};int n=0;
  if(*p)for(;;){
    char *start=p;int depth=0;
    while(*p){if(*p==','&&!depth)break;if(*p=='(')depth++;if(*p==')'&&--depth<0)return -1;p++;}
    int more=*p!=0;if(more)*p++=0;
    if(depth||!*trim(start)||n==3)return -1;
    if(!parse(trim(start),a+n++))return 0;
    if(!more)break;
  }
  int status=encode(m,a,n,out);
  if(status!=1||out->size>sizeof out->bytes)return 0;
  if(out->reloc_type==R_X86_64_PC32||out->reloc_type==R_X86_64_PLT32)
    out->addend-=(long long)(out->size-out->reloc_offset);
  return 1;
}
