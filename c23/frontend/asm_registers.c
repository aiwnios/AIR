#include "asm_registers.h"
#include <ctype.h>
#include <stddef.h>
#include <string.h>

typedef struct { const char *b,*e; } Slice;
static Slice trim(Slice s){
  while(s.b<s.e && isspace((unsigned char)*s.b))++s.b;
  while(s.b<s.e && isspace((unsigned char)s.e[-1]))--s.e;
  return s;
}
static bool eq(Slice s,const char *k){return (size_t)(s.e-s.b)==strlen(k)&&!memcmp(s.b,k,strlen(k));}
static bool symchar(char c){return isalnum((unsigned char)c)||c=='_'||c=='.'||c=='$';}
/* No quotes, register escapes, assembler macros, or compound expressions
   that could introduce a new opcode. GAS still validates the expression. */
static bool expression(Slice s){
  s=trim(s);if(s.b==s.e)return false;
  for(const char *p=s.b;p<s.e;++p)
    if(!symchar(*p)&&!isspace((unsigned char)*p)&&!strchr("+-",*p))return false;
  return true;
}
typedef enum { REG, MEM, IMM, PLACE } OperandKind;
typedef struct { OperandKind kind; unsigned bit,width,addr; } Operand;
static const char *const regs[16][4]={
 {"al","ax","eax","rax"},{"cl","cx","ecx","rcx"},{"dl","dx","edx","rdx"},{"bl","bx","ebx","rbx"},
 {"spl","sp","esp","rsp"},{"bpl","bp","ebp","rbp"},{"sil","si","esi","rsi"},{"dil","di","edi","rdi"},
 {"r8b","r8w","r8d","r8"},{"r9b","r9w","r9d","r9"},{"r10b","r10w","r10d","r10"},{"r11b","r11w","r11d","r11"},
 {"r12b","r12w","r12d","r12"},{"r13b","r13w","r13d","r13"},{"r14b","r14w","r14d","r14"},{"r15b","r15w","r15d","r15"}
};
static bool reg(Slice s,bool ext,Operand *o){
  if(s.b==s.e||*s.b++!='%')return false;
  if(ext && (s.b==s.e||*s.b++!='%'))return false;
  for(unsigned r=0;r<16;r++)for(unsigned w=0;w<4;w++)if(eq(s,regs[r][w])){
    *o=(Operand){.kind=REG,.bit=1u<<r,.width=8u<<w};return true;
  }
  static const char *const hi[]={"ah","ch","dh","bh"};
  for(unsigned r=0;r<4;++r)if(eq(s,hi[r])){
    *o=(Operand){.kind=REG,.bit=1u<<r,.width=8};return true;
  }
  if(eq(s,"rip")||eq(s,"eip")){*o=(Operand){.kind=REG,.width=eq(s,"rip")?64:32};return true;}
  return false;
}
static bool placeholder(Slice s,Operand *o){
  if(s.b==s.e||*s.b++!='%')return false;
  unsigned width=0;
  if(s.b<s.e&&strchr("bwkqh",*s.b)){
    char c=*s.b++;width=c=='w'?16:c=='k'?32:c=='q'?64:8;
  }
  if(s.b==s.e)return false;
  if(*s.b=='['){
    if(*--s.e!=']'||++s.b==s.e)return false;
    for(const char *p=s.b;p<s.e;++p)if(!symchar(*p))return false;
  }else{
    for(const char *p=s.b;p<s.e;++p)if(!isdigit((unsigned char)*p))return false;
  }
  *o=(Operand){.kind=PLACE,.width=width};return true;
}
static bool operand(Slice s,bool ext,Operand *o){
  s=trim(s);if(s.b==s.e)return false;
  if(reg(s,ext,o))return o->bit!=0; /* RIP isn't an instruction destination. */
  if(ext&&placeholder(s,o))return true;
  if(*s.b=='$'){*o=(Operand){.kind=IMM};return expression((Slice){s.b+1,s.e});}
  const char *p=s.b;
  while(p<s.e&&*p!='(')++p;
  *o=(Operand){.kind=MEM};
  if(p==s.e)return expression(s);
  Slice disp=trim((Slice){s.b,p});
  if(disp.b!=disp.e&&!expression(disp))return false;
  if(s.e[-1]!=')')return false;
  const char *end=s.e-1, *start=++p;
  unsigned field=0, width=0;
  bool index=false, have_addr=false;
  for(;p<=end;++p)if(p==end||*p==','){
    Slice f=trim((Slice){start,p});Operand r;
    if(field<2){
      if(f.b==f.e){if(field==1)return false;}
      else if(reg(f,ext,&r)){
        if((r.width!=32&&r.width!=64)||(!r.bit&&(field||p!=end))||
           (field&&(r.bit&(1u<<4)))||(width&&width!=r.width))return false;
        width=r.width;o->addr|=r.bit;index|=field==1;have_addr=true;
      }else if(ext&&placeholder(f,&r)){index|=field==1;have_addr=true;}
      else return false;
    }else if(field!=2||!index||!(eq(f,"1")||eq(f,"2")||eq(f,"4")||eq(f,"8")))return false;
    ++field;start=p+1;
  }
  return have_addr;
}
static bool instruction(Slice op,Slice rest,bool ext,unsigned *live,AsmRegisterEffects *out){
  unsigned width=0;
  if(op.e-op.b==4){
    char c=*--op.e;width=c=='b'?8:c=='w'?16:c=='l'?32:c=='q'?64:0;
    if(!width)return false;
  }
  bool lea=eq(op,"lea"),sub=eq(op,"sub");
  if(!lea&&!sub&&!eq(op,"mov"))return false;
  const char *sep=NULL;
  int nest=0;
  for(const char *p=rest.b;p<rest.e;++p){
    if(*p=='('){if(nest++)return false;}
    if(*p==')'){if(!nest--)return false;}
    if(*p==','&&!nest){if(sep)return false;sep=p;}
  }
  Operand a,b;
  if(nest||!sep||!operand((Slice){rest.b,sep},ext,&a)||
     !operand((Slice){sep+1,rest.e},ext,&b)||b.kind==IMM)return false;
  if(lea&&(a.kind!=MEM||(b.kind!=REG&&b.kind!=PLACE)))return false;
  if((a.kind==MEM&&b.kind==MEM)||(a.width&&b.width&&a.width!=b.width)||
     (width&&((a.width&&a.width!=width)||(b.width&&b.width!=width))))return false;
  /* Disallow authored stack/frame state in this cross-fragment subset. The
     ordinary isolated-inline-asm route still handles its own stack rules. */
  unsigned used=a.bit|a.addr|b.addr;
  if(sub||b.width==8||b.width==16)used|=b.bit;
  if((used|b.bit)&((1u<<4)|(1u<<5)))return false;
  out->inputs|=used&~*live;
  out->writes|=b.bit;
  out->writes_flags|=sub;
  *live|=b.bit;
  return true;
}

bool fe_asm_register_effects(const char *text,bool ext,AsmRegisterEffects *result){
  AsmRegisterEffects out={0};
  unsigned live=0;
  bool side=false, pushed=false, skip_data=false;
  const char *p=text;
  while(*p){
    const char *start=p;
    while(*p&&*p!=';'&&*p!='\n'&&*p!='#')++p;
    Slice line=trim((Slice){start,p});
    if(*p=='#')while(*p&&*p!='\n')++p;
    if(*p)++p;
    if(line.b==line.e)continue;
    if(!skip_data){
      /* Label declarations do not alter machine state. Branches targeting
         other fragments are stripped and validated by the CFG planner. */
      while(line.b<line.e){
        const char *s=line.b;while(s<line.e&&symchar(*s))++s;
        if(s==line.b||s==line.e||*s!=':')break;
        line=trim((Slice){s+1,line.e});
      }
      if(line.b==line.e)continue;
      const char *s=line.b;while(s<line.e&&symchar(*s))++s;
      Slice rhs=trim((Slice){s,line.e});
      if(s>line.b&&rhs.b<rhs.e&&*rhs.b=='='){
        if(eq((Slice){line.b,s},".")||isdigit((unsigned char)*line.b)||
           !expression((Slice){rhs.b+1,rhs.e}))return false;
        continue;
      }
    }
    const char *q=line.b;
    while(q<line.e&&!isspace((unsigned char)*q))++q;
    Slice op={line.b,q},args=trim((Slice){q,line.e});
    if(skip_data){
      /* Unprefixed short relative jmp .+6 skips exactly a following
         four-byte i32 datum. No label or second operand may intervene. */
      if(!eq(op,".int")||!expression(args))return false;
      skip_data=false;continue;
    }
    if(eq(op,".set")){
      const char *name_end=args.b;
      while(name_end<args.e&&symchar(*name_end))++name_end;
      Slice name={args.b,name_end},rhs=trim((Slice){name_end,args.e});
      /* An exact assignment of the current location to a literal name
         changes no registers or code bytes. Never admit writing dot. */
      if(name.b==name.e||eq(name,".")||isdigit((unsigned char)*name.b)||
         rhs.b==rhs.e||*rhs.b!=','||!eq(trim((Slice){rhs.b+1,rhs.e}),"."))return false;
      continue;
    }
    if(eq(op,".text")&&args.b==args.e&&!pushed){side=false;continue;}
    if(eq(op,".data")&&args.b==args.e&&!side){side=true;continue;}
    if(eq(op,".previous")&&args.b==args.e&&side&&!pushed){side=false;continue;}
    if(eq(op,".pushsection")&&(eq(args,"\".data\"")||eq(args,".data"))&&!side){
      side=true;pushed=true;continue;
    }
    if(eq(op,".popsection")&&args.b==args.e&&pushed){
      side=false;pushed=false;continue;
    }
    if(side){
      if(!eq(op,".int")||!expression(args))return false;
      continue;
    }
    if(eq(op,"jmp")&&eq(args,".+6")){skip_data=true;continue;}
    if(!instruction(op,args,ext,&live,&out))return false;
  }
  if(side||pushed||skip_data)return false;
  *result=out;
  return true;
}
