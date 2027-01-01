#define _POSIX_C_SOURCE 200809L
#include "asm_air.h"
#include "../../tools/assemblair/ias.h"
#include "../../tools/assemblair/x64_encode.h"
#include "../../tools/assemblair/assemblair_ir.h"
#include "../../tools/assemblair/contract.h"
#include <ctype.h>
#include <elf.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* Pins exclude all instruction input/output homes from AIR's allocation pool.
 * We keep rax unpinned: AIR returns C results in it, and its pin epilogue may
 * restore the pin home after a return value has been selected. Fixed a/b/c/d
 * constraints use a swap around the actual authored instruction. */
enum { DIRECT_VOLATILE_HOMES=6, MAX_SCRATCH=11 };
/* Hidden calls can clobber all volatile registers. Use real callee-saved
 * pins under pressure, leaving RAX/RCX/RDX to AIR's three GPR temporaries. */
static const int homes[MAX_SCRATCH]={10,11,8,9,6,7,12,13,14,15,3};
static bool scratch_home(int reg){
  for(unsigned i=0;i<DIRECT_VOLATILE_HOMES;i++)if(homes[i]==reg)return true;
  return false;
}
static const char *const names[16][4]={
 {"al","ax","eax","rax"},{"cl","cx","ecx","rcx"},{"dl","dx","edx","rdx"},
 {"bl","bx","ebx","rbx"},{"spl","sp","esp","rsp"},{"bpl","bp","ebp","rbp"},
 {"sil","si","esi","rsi"},{"dil","di","edi","rdi"},
 {"r8b","r8w","r8d","r8"},{"r9b","r9w","r9d","r9"},{"r10b","r10w","r10d","r10"},
 {"r11b","r11w","r11d","r11"},{"r12b","r12w","r12d","r12"},{"r13b","r13w","r13d","r13"},
 {"r14b","r14w","r14d","r14"},{"r15b","r15w","r15d","r15"}
};
static int register_id(const char *s) {
  if (*s=='%')s++;
  for(int r=0;r<16;r++) for(int j=0;j<4;j++) if(!strcmp(names[r][j],s))return r;
  return -1;
}
/* Non-GPR clobber names remain on the opaque path. The current checked
   integer-only contract deliberately declines them rather than guessing
   their vector, mask, x87, or status state. */
static bool asm_non_gpr_clobber(const char *s) {
  const char *p;
  if (!strncmp(s,"xmm",3)||!strncmp(s,"ymm",3)||!strncmp(s,"zmm",3)) p=s+3;
  else if (s[0]=='k') return s[1]>='0'&&s[1]<='7'&&!s[2];
  else if (!strncmp(s,"mm",2)) p=s+2;
  else if (!strcmp(s,"st")||!strcmp(s,"fpsr")) return true;
  else if (!strncmp(s,"st(",3)) p=s+3;
  else return false;
  if (!isdigit((unsigned char)*p)) return false;
  char *end; unsigned long n=strtoul(p,&end,10);
  if (!strncmp(s,"st(",3)) { if (end[0]!=')'||end[1]) return false; return n<8; }
  return !*end && n<(!strncmp(s,"mm",2)?8u:32u);
}
bool fe_asm_valid_gpr(const char *name){
  int r=register_id(name);return r>=0&&r!=4&&r!=5;
}
const char *fe_asm_att_template(SrcLoc loc,const char *pattern){
  if(!strchr(pattern,'{'))return pattern;
  char *active=fe_alloc(strlen(pattern)+1);size_t n=0;
  bool selected=false,discard=false;
  for(const char *p=pattern;*p;p++){
    char c=*p;
    if(c=='%'&&p[1]&&strchr("%{|}",p[1])){
      /* Retain chosen escapes for the actual operand expansion. Ignore
         escaped separators even in the inactive dialect. */
      if(!discard){active[n++]=c;active[n++]=p[1];}
      p++;continue;
    }
    if(discard){
      if(c=='}'){discard=false;selected=false;}
      continue;
    }
    if(c=='{'){
      if(selected)fe_error(loc,"nested assembly dialect alternative");
      selected=true;continue;
    }
    if(selected&&c=='|'){discard=true;continue;}
    if(selected&&c=='}'){selected=false;continue;}
    active[n++]=c;
  }
  if(discard)fe_error(loc,"unterminated assembly dialect alternative");
  active[n]=0;return active;
}
static int fixed_reg(char c) {
  switch(c) { case 'a':return 0;case 'b':return 3;case 'c':return 1;case 'd':return 2;
    case 'S':return 6;case 'D':return 7;default:return -1; }
}
bool fe_asm_flag_constraint(const char *c){return !strncmp(c,"=@cc",4);}
static const char *flag_mnemonic(SrcLoc loc,const char *condition,bool recover){
  static const struct {const char *aliases[4];const char *op;} rules[]={
    {{"o"},"seto"},{{"no"},"setno"},{{"b","c","nae"},"setc"},{{"ae","nb","nc"},"setnc"},
    {{"e","z"},"sete"},{{"ne","nz"},"setne"},{{"be","na"},"setna"},{{"a","nbe"},"seta"},
    {{"s"},"sets"},{{"ns"},"setns"},{{"p"},"setp"},{{"np"},"setnp"},
    {{"l","nge"},"setl"},{{"ge","nl"},"setge"},{{"le","ng"},"setle"},{{"g","nle"},"setg"}
  };
  for(size_t j=0;j<sizeof(rules)/sizeof(*rules);j++)
    for(unsigned k=0;k<4&&rules[j].aliases[k];k++)
      if(!strcmp(condition,rules[j].aliases[k]))return rules[j].op;
  const char *message=strchr(condition,',')?
    "alternatives not allowed in 'asm' flag output":"unknown 'asm' flag output condition '%s'";
  if(recover){fe_semantic_error(loc,message,condition);return NULL;}
  fe_error(loc,message,condition);
}
void fe_asm_check_flag_output(SrcLoc loc,const char *constraint,Type *type){
  if(!fe_asm_flag_constraint(constraint)||!flag_mnemonic(loc,constraint+4,true))return;
  /* Hard errors independent of the eventual native output carrier.
     Small GNU records with a scalar machine mode can be valid; do
     not reject every aggregate at the syntax boundary. */
  TypeKind k=type->kind;
  bool aggregate=k==TY_STRUCT||k==TY_UNION||k==TY_ARRAY;
  unsigned n=type->size;
  if(k==TY_FLOAT||k==TY_COMPLEX||k==TY_VOID||k==TY_FN||
     (aggregate&&(!n||n>16||(n&(n-1)))))
    fe_semantic_error(loc,"invalid type for 'asm' flag output");
}
typedef struct {
  size_t source_offset,symbol_len;
  const char *symbol;
  uint64_t address;
  bool relocated;
} CallSite;

typedef struct {
  const AirCAsmOperand *operand;
  size_t offset;
} AddressUse;
typedef struct {
  size_t offset;
  unsigned label;
  uint64_t address;
  bool forward,relocated;
} LocalJump;
typedef struct {
  size_t offset;
  unsigned label;
  char direction;
  uint64_t address,target;
  bool relocated;
} LocalPush;
typedef struct {
  const char *symbol;
  uint64_t addend;
  unsigned reg;
  bool verified;
} WeakMovabs;
enum {AUX_ENTRY,AUX_COND,AUX_JMP,AUX_END};
typedef struct {
  size_t spelling[4];
  uint64_t address[4];
  unsigned section,label,condition,yes,no;
  const AirCAsmOperand *test_operand;
  bool present,ambiguous,validated;
} AuxSite;

typedef struct {
  char *s;size_t len,cap;SrcLoc loc;
  size_t *symbol_offsets,nsymbols,symbol_cap;
  AddressUse *addresses;
  size_t naddresses,address_cap;
  CallSite *calls;size_t ncalls,call_cap;
  LocalJump *jumps;size_t njumps,jump_cap;
  LocalPush *pushes;size_t npushes,push_cap;
  WeakMovabs movabs;
  AuxSite aux;
  unsigned site_id,goto_count;
  uint64_t successors[AIR_ASM_MAX_OPS];
  const char *frame_symbols[AIR_ASM_MAX_OPS];unsigned nframe;
} Text;
static void append(Text *t,const char *s,size_t n) {
  if(n>1u<<20 || t->len>(1u<<20)-n)fe_error(t->loc,"assembler template too large");
  if(t->len+n+1>t->cap){size_t cap=(t->len+n+64)*2;char *v=fe_alloc(cap);
    if(t->len)memcpy(v,t->s,t->len);
    t->s=v;t->cap=cap;}
  memcpy(t->s+t->len,s,n);t->len+=n;t->s[t->len]=0;
}
static void print(Text *t,const char *fmt,...) {
  char b[256];va_list ap;va_start(ap,fmt);int n=vsnprintf(b,sizeof b,fmt,ap);va_end(ap);
  if(n<0 || (size_t)n>=sizeof b)fe_error(t->loc,"assembler formatting overflow");
  append(t,b,(size_t)n);
}
static unsigned asm_decimal(SrcLoc at,const char **pp) {
  const char *p=*pp;
  if(!isdigit((unsigned char)*p))fe_error(at,"expected asm operand number");
  unsigned i=0;
  while(isdigit((unsigned char)*p)){
    if(i>1000)fe_error(at,"asm operand index too large");
    i=i*10+(*p++-'0');
  }
  *pp=p;return i;
}
static unsigned operand_index(SrcLoc at,const char **pp,const AirCAsmOperand *ops,unsigned n) {
  const char *p=*pp;
  if(*p=='['){const char *q=strchr(++p,']');if(!q)fe_error(at,"unterminated symbolic asm operand");
    for(unsigned i=0;i<n;i++)if(ops[i].name && strlen(ops[i].name)==(size_t)(q-p) && !memcmp(ops[i].name,p,(size_t)(q-p))){*pp=q+1;return i;}
    fe_error(at,"unknown symbolic asm operand");}
  unsigned i=asm_decimal(at,pp);
  if(i>=n)fe_error(at,"asm operand index out of bounds");
  return i;
}
static int fresh(SrcLoc l,unsigned *used,unsigned avoid) {
  for(unsigned j=0;j<MAX_SCRATCH;j++){int r=homes[j];if(!((*used|avoid)&(1u<<r))){*used|=1u<<r;return r;}}
  fe_error(l,"asm needs more simultaneously independent register homes than supported");
}
/* Hosted staging files follow the driver's TMPDIR contract. A sandbox or a
   read-only/full /tmp must not break inline assembly. */
static const char *staging_dir(void) {
  const char *dir = getenv("TMPDIR");
  return dir && *dir ? dir : "/tmp";
}
static char *staging_path(const char *stem) {
  const char *dir = staging_dir();
  size_t n = strlen(dir) + strlen(stem) + 16;
  char *path = fe_alloc(n);
  snprintf(path, n, "%s/%s-XXXXXX", dir, stem);
  return path;
}
static FILE *staging_file(SrcLoc loc) {
  char *path = staging_path("air-c23-input");
  int fd = mkstemp(path);
  if (fd < 0) fe_error(loc, "cannot create temporary file in %s", staging_dir());
  unlink(path);
  FILE *f = fdopen(fd, "w+b");
  if (!f) { close(fd); fe_error(loc, "cannot open temporary file"); }
  return f;
}
static unsigned width_index(SrcLoc l,unsigned n) {
  if(n<=8)return 0;
  if(n<=16)return 1;
  if(n<=32)return 2;
  if(n<=64)return 3;
  fe_error(l,"asm operand is wider than a GPR");
}
static uint64_t immediate_bits(const AirCAsmOperand *o){
  uint64_t v=o->imm;
  if(o->bits&&o->bits<64){
    uint64_t mask=(UINT64_C(1)<<o->bits)-1;
    v&=mask;
    if(!o->is_unsigned&&(v>>(o->bits-1)))v|=~mask;
  }
  return v;
}
static bool immediate_fits(const AirCAsmOperand *o,char code){
  if(!o->integer_const||!o->bits||o->bits>64)return false;
  uint64_t v=immediate_bits(o);int64_t sv=(int64_t)v;
  /* GCC evaluates e/Z on the constant's own mode, sign-extended to the
     host word regardless of the C type's signedness. */
  uint64_t raw=o->bits<64?o->imm&((UINT64_C(1)<<o->bits)-1):o->imm;
  int64_t msv=(int64_t)(raw<<(64-o->bits))>>(64-o->bits);
  switch(code){
    case 'I':return v<=31;
    case 'J':return v<=63;
    case 'K':return sv>=INT8_MIN&&sv<=INT8_MAX;
    case 'L':return v==0xff||v==0xffff;
    case 'M':return v<=3;
    case 'N':return v<=255;
    case 'e':return msv>=INT32_MIN&&msv<=INT32_MAX;
    case 'Z':return msv>=0&&(uint64_t)msv<=UINT32_MAX;
    default:return true; /* unrestricted integer i/n/g alternatives */
  }
}
/* Recognize the explicit LEA form without generalizing %c immediates
   in measured code. Require the exact RIP source spelling and opcode. */
static bool symbolic_lea_source(const Text *t,const char *tail){
  if(strncmp(tail,"(%%rip),",sizeof("(%%rip),")-1)||!t->s)return false;
  const char *end=t->s+t->len,*p=end;
  while(p>t->s&&(p[-1]==' '||p[-1]=='\t'))p--;
  if(p==end||p-t->s<4||memcmp(p-4,"leaq",4))return false;
  p-=4;
  while(p>t->s&&(p[-1]==' '||p[-1]=='\t'))p--;
  return p==t->s||p[-1]=='\n'||p[-1]==';';
}
static void xmm_move(Text *t,const AirCAsmOperand *o,int pin,unsigned xmm,bool store){
  unsigned bytes=o->bits?o->bits/8:16;
  const char *r=names[pin][3];
  if(bytes==64){
    if(store)print(t,"\nvmovdqu64 %%zmm%u, (%%%s)\n",xmm,r);
    else print(t,"vmovdqu64 (%%%s), %%zmm%u\n",r,xmm);
  }else if(bytes==32){
    if(store)print(t,"\nvmovdqu %%ymm%u, (%%%s)\n",xmm,r);
    else print(t,"vmovdqu (%%%s), %%ymm%u\n",r,xmm);
  }else if(bytes==16){
    if(store)print(t,"\nmovdqu %%xmm%u, (%%%s)\n",xmm,r);
    else print(t,"movdqu (%%%s), %%xmm%u\n",r,xmm);
  }else if(bytes==4){
    if(store)print(t,"\nmovss %%xmm%u, (%%%s)\n",xmm,r);
    else if(o->addressable)print(t,"movss (%%%s), %%xmm%u\n",r,xmm);
    else print(t,"movd %%%s, %%xmm%u\n",r,xmm);
  }else if(bytes==8){
    if(store)print(t,"\nmovsd %%xmm%u, (%%%s)\n",xmm,r);
    else if(o->addressable)print(t,"movsd (%%%s), %%xmm%u\n",r,xmm);
    else print(t,"movq %%%s, %%xmm%u\n",r,xmm);
  }else fe_error(t->loc,"unsupported scalar XMM asm operand width");
}
static void render_operand(Text *t,const AirCAsmOperand *o,const AirCAsmBinding *b,int r,char mod,const char *tail) {
  if(mod=='z'){
    /* GCC's %z prints only the opcode suffix for the operand's mode. */
    if(b->loc==ASM_IMMEDIATE||b->loc==ASM_SYMBOL||b->loc==ASM_FLAG||b->loc==ASM_XMM_VECTOR)
      fe_error(t->loc,"asm '%%z' modifier requires an integer register or memory operand");
    char suffix=o->bits==8?'b':o->bits==16?'w':o->bits==32?'l':o->bits==64?'q':0;
    if(!suffix)fe_error(t->loc,"asm '%%z' modifier requires an 8/16/32/64-bit operand");
    append(t,&suffix,1);return;
  }
  if(o->stack_pointer && mod && mod!='q')fe_error(t->loc,"reserved stack register requires a 64-bit asm operand");
  if(b->loc==ASM_FLAG)fe_error(t->loc,"invalid use of asm flag output");
  if(b->loc==ASM_SYMBOL){
    if(mod&&mod!='c'&&mod!='p'&&mod!='P'&&mod!='a')fe_error(t->loc,"unsupported symbolic asm modifier '%%%c'",mod);
    const char *symbol=o->symbol;
    size_t n=strspn(symbol,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._$");
    if(!n||symbol[n]||isdigit((unsigned char)symbol[0]))fe_error(t->loc,"unsupported symbolic asm name");
    if(mod=='a'||(mod=='c'&&symbolic_lea_source(t,tail))){
      if(t->naddresses==t->address_cap){
        size_t cap=t->address_cap?t->address_cap*2:8;
        AddressUse *next=fe_alloc(cap*sizeof(*next));
        if(t->naddresses)memcpy(next,t->addresses,t->naddresses*sizeof(*next));
        t->addresses=next;t->address_cap=cap;
      }
      t->addresses[t->naddresses++]=(AddressUse){o,t->len};
      append(t,symbol,n);
      if(o->addend)print(t,"%+" PRId64,o->addend);
      if(mod=='a')append(t,"(%rip)",6);
      return;
    }
    if(t->nsymbols==t->symbol_cap){
      size_t cap=t->symbol_cap?t->symbol_cap*2:8;
      size_t *next=fe_alloc(cap*sizeof(*next));
      if(t->nsymbols)memcpy(next,t->symbol_offsets,t->nsymbols*sizeof(*next));
      t->symbol_offsets=next;t->symbol_cap=cap;
    }
    t->symbol_offsets[t->nsymbols++]=t->len;
    if(!mod)append(t,"$",1);
    append(t,symbol,n);
    if(o->addend)print(t,"%+" PRId64,o->addend);
  }else if(b->loc==ASM_IMMEDIATE){
    if(mod && mod!='c' && mod!='n')fe_error(t->loc,"unsupported asm immediate modifier '%%%c'",mod);
    uint64_t v=immediate_bits(o);
    if(!mod)append(t,"$",1);
    if(mod=='n')v=0-v;
    if(o->is_unsigned && mod!='n')print(t,"%" PRIu64,v);else print(t,"%" PRId64,(int64_t)v);
  }else if(b->loc==ASM_XMM_VECTOR){
    if(mod&&mod!='x'&&!(mod=='t'&&o->bits>=256)&&!(mod=='g'&&o->bits==512))fe_error(t->loc,"unsupported SIMD register modifier");
    print(t,(mod=='g'||(!mod&&o->bits==512))?"%%zmm%u":(mod=='t'||(!mod&&o->bits==256))?"%%ymm%u":"%%xmm%u",b->xmm);
  }else if(b->loc==ASM_FRAME_MEMORY){
    if(mod)fe_error(t->loc,"unsupported asm frame memory modifier");
    print(t,"%s(%%rbp)",o->frame_symbol);
  }else if(b->loc==ASM_MEMORY){
    if(mod)fe_error(t->loc,"unsupported asm memory modifier");
    print(t,"(%%%s)",names[r][3]);
  }else if(b->loc==ASM_ADDRESS){
    if(mod&&mod!='a'&&mod!='P'&&mod!='p')fe_error(t->loc,"unsupported asm address modifier '%%%c'",mod);
    if(mod=='a')print(t,"(%%%s)",names[r][3]);
    else print(t,"%%%s",names[r][3]);
  }else{
    unsigned width=mod=='b'?0:mod=='w'?1:mod=='k'?2:mod=='q'?3:width_index(t->loc,o->bits);
    if(mod && !strchr("bwkqh",mod))fe_error(t->loc,"unsupported asm register modifier");
    if(mod=='h'){if(r>3)fe_error(t->loc,"high-byte operand requires an a/b/c/d register");print(t,"%%%ch","acdb"[r]);}
    else print(t,"%%%s",names[r][width]);
  }
}
static bool token_is(const char *p,size_t n,const char *s){
  return strlen(s)==n&&!memcmp(p,s,n);
}
static void side_section_name(SrcLoc l,const char *arg,const char *active){
  while(*arg==' '||*arg=='\t')arg++;
  bool quoted=*arg=='"';if(quoted)arg++;
  const char *last=arg;
  while(isalnum((unsigned char)*last)||*last=='.'||*last=='_'||*last=='$')last++;
  size_t n=(size_t)(last-arg);
  if(!n || (quoted&&*last!='"'))fe_error(l,"expected a literal inline assembler section name");
  char after=last[quoted];
  if(after && !strchr(" \t,;\n#",after))fe_error(l,"invalid inline assembler section name");
  if(token_is(arg,n,".text") || (active&&token_is(arg,n,active)))
    fe_error(l,"inline asm side section may not alias the measured code section");
}
static const char call_marker[]="__air_c23_measure_call_";
static const char push_marker[]="__air_c23_measure_push_";
static const char push_target_marker[]="__air_c23_measure_push_target_";
#include "asm_air_aux.inc"

/* GAS must resolve a plain directional local label in this snippet.  The
   64-bit push of its address always has a sign-extended imm32 field; keep
   the final assembly symbolic so the linker relocates the actual section. */
static void find_local_push(Text *t,const char *p){
  const char *q=p;
  if(!aux_mnemonic(&q,"pushq")&&!aux_mnemonic(&q,"push"))return;
  if(*q++!='$')return;
  unsigned label;
  if(!aux_number(&q,&label)||(*q!='f'&&*q!='b')||!aux_end_stmt(q+1))return;
  if(t->npushes==t->push_cap){
    size_t cap=t->push_cap?t->push_cap*2:4;
    LocalPush *sites=fe_alloc(cap*sizeof(*sites));
    if(t->npushes)memcpy(sites,t->pushes,t->npushes*sizeof(*sites));
    t->pushes=sites;t->push_cap=cap;
  }
  t->pushes[t->npushes++]=(LocalPush){.offset=(size_t)(p-t->s),.label=label,
    .direction=*q,.address=UINT64_MAX,.target=UINT64_MAX};
}

/* Only an authored, unprefixed near call to a literal symbol can be
   replayed with an external text relocation. Its E8 + rel32 always
   occupies five bytes, irrespective of the link destination. */
static const char *find_direct_call(Text *t,const char *p,bool measured){
  const char *q=p;
  while(isalpha((unsigned char)*q))q++;
  if(!token_is(p,(size_t)(q-p),"call")&&!token_is(p,(size_t)(q-p),"callq"))return NULL;
  if(*q!=' '&&*q!='\t')return NULL;
  do q++;while(*q==' '||*q=='\t');
  if(!isalpha((unsigned char)*q)&&*q!='_')return NULL;
  const char *name=q;
  q+=strspn(q,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._$");
  size_t len=(size_t)(q-name);
  if(!strncmp(q,"@PLT",4)||!strncmp(q,"@plt",4))q+=4;
  while(*q==' '||*q=='\t')q++;
  if(*q&&!strchr(";\n#",*q))return NULL;

  if(!measured)return name;
  if(t->ncalls==t->call_cap){
    size_t cap=t->call_cap?t->call_cap*2:4;
    CallSite *sites=fe_alloc(cap*sizeof(*sites));
    if(t->ncalls)memcpy(sites,t->calls,t->ncalls*sizeof(*sites));
    t->calls=sites;t->call_cap=cap;
  }
  t->calls[t->ncalls++]=(CallSite){.source_offset=(size_t)(p-t->s),
    .symbol=name,.symbol_len=len,.address=UINT64_MAX};
  return name;
}
/* Retain CFI across only byte sequences known not to modify RSP/RBP.
   Linux ALTERNATIVE stores data in a non-executable metadata section and
   emits the RDPID EAX replacement in a separate executable section. */
enum CfiSection {CFI_MAIN,CFI_META,CFI_ALT,CFI_OTHER};
static enum CfiSection cfi_pushsection(const char *p,const char *end){
  while(p<end&&isspace((unsigned char)*p))p++;
  const char *name=p;while(p<end&&*p!=','&&!isspace((unsigned char)*p))p++;
  size_t n=p-name;
  while(p<end&&isspace((unsigned char)*p))p++;
  if(p==end||*p++!=',')return CFI_OTHER;
  while(p<end&&isspace((unsigned char)*p))p++;
  if(token_is(name,n,".altinstructions")&&end-p==3&&!memcmp(p,"\"a\"",3))return CFI_META;
  if(token_is(name,n,".altinstr_replacement")&&end-p==4&&!memcmp(p,"\"ax\"",4))return CFI_ALT;
  return CFI_OTHER;
}
static bool cfi_literal_byte(const char **at,const char *end,unsigned expect){
  const char *p=*at;
  while(p<end&&isspace((unsigned char)*p))p++;
  if(p==end||!isdigit((unsigned char)*p))return false;
  char *after;
  unsigned long value=strtoul(p,&after,0);
  if(after>end||value!=expect)return false;
  p=after;while(p<end&&isspace((unsigned char)*p))p++;
  *at=p;return true;
}
static bool cfi_rdpid_eax(const char *p,const char *end){
  static const unsigned encoding[]={0xf3,0x0f,0xc7,0xf8};
  for(unsigned j=0;j<4;j++){
    if(!cfi_literal_byte(&p,end,encoding[j]))return false;
    if(j<3&&(p==end||*p++!=','))return false;
  }
  return p==end;
}
static bool cfi_nop_padding(const char *p,const char *end){
  /* The repeat count must have been accepted by GAS during measurement.
     The final fill byte is literal 0x90, not an expression or a relocation. */
  const char *comma=NULL;
  for(;p<end;p++)if(*p==',')comma=p;
  if(!comma)return false;
  p=comma+1;
  return cfi_literal_byte(&p,end,0x90)&&p==end;
}
static bool code_align_name(const char *p,size_t n){
  return token_is(p,n,".align")||token_is(p,n,".balign")||token_is(p,n,".p2align");
}
static unsigned bounded_literal(SrcLoc at,const char **p,unsigned max){
  while(**p==' '||**p=='\t')++*p;
  if(!isdigit((unsigned char)**p))
    fe_error(at,"inline code alignment requires a nonnegative integer literal");
  char *end=NULL;unsigned long val=strtoul(*p,&end,0);
  if(val>max)fe_error(at,"inline code alignment literal exceeds %u",max);
  *p=end;while(**p==' '||**p=='\t')++*p;
  return (unsigned)val;
}
static unsigned verify_code_align(SrcLoc at,const char *name,size_t n){
  const char *p=name+n;bool exponent=token_is(name,n,".p2align");
  unsigned a=bounded_literal(at,&p,exponent?12:4096);
  if(exponent)a=1u<<a;
  if(!a || (a&(a-1)))fe_error(at,"inline code alignment must be a positive power of two");
  if(*p==','){
    p++;while(*p==' '||*p=='\t')p++;
    if(*p!=',' && bounded_literal(at,&p,255)!=0x90)
      fe_error(at,"inline code alignment requires default or 0x90 NOP fill");
    if(*p==','){p++;(void)bounded_literal(at,&p,4096);}
  }
  if(*p&&!strchr(";\r\n#",*p))fe_error(at,"invalid inline code alignment operands");
  return a;
}
bool fe_asm_cfi_opaque_data(const char *text){
  enum CfiSection stack[33]={CFI_MAIN};unsigned depth=0;
  for(const char *p=text;*p;){
    while(isspace((unsigned char)*p)||*p==';')p++;
    if(!*p)break;
    const char *end=p;
    while(*end&&*end!=';'&&*end!='\n'&&*end!='#'){
      if(*end=='"'){end++;while(*end&&*end!='"'){if(*end=='\\'&&end[1])end++;end++;}if(*end)end++;}
      else end++;
    }
    const char *next=end;
    if(*next=='#')while(*next&&*next!='\n')next++;
    if(*next)next++;
    while(end>p&&isspace((unsigned char)end[-1]))end--;
    while(p<end){
      const char *q=p;
      while(q<end&&(isalnum((unsigned char)*q)||*q=='_'||*q=='.'||*q=='$'))q++;
      if(q==p||q==end||*q!=':')break;
      p=q+1;while(p<end&&isspace((unsigned char)*p))p++;
    }
    const char *z=p;
    while(z<end&&(isalnum((unsigned char)*z)||*z=='.'||*z=='_'))z++;
    size_t n=z-p;
    if(token_is(p,n,".pushsection")){
      if(depth==32)return true;
      stack[++depth]=cfi_pushsection(z,end);
    }else if(token_is(p,n,".popsection")){
      if(!depth)return true;
      depth--;
    }else if(stack[depth]!=CFI_META&&p<end&&*p=='.'){
      if((!depth&&code_align_name(p,n))||
         (token_is(p,n,".byte")&&stack[depth]==CFI_ALT&&cfi_rdpid_eax(z,end))||
         (token_is(p,n,".skip")&&cfi_nop_padding(z,end))) {
        /* Neither the decoded instruction nor the fill changes the frame. */
      }else if(token_is(p,n,".byte")||token_is(p,n,".word")||token_is(p,n,".long")||
               token_is(p,n,".short")||token_is(p,n,".quad")||token_is(p,n,".2byte")||
               token_is(p,n,".4byte")||token_is(p,n,".8byte")||token_is(p,n,".ascii")||
               token_is(p,n,".asciz")||token_is(p,n,".string")||token_is(p,n,".skip")||
               token_is(p,n,".zero")||token_is(p,n,".balign")||token_is(p,n,".p2align"))return true;
    }
    p=next;
  }
  return depth!=0;
}

static const char *directive_symbol(SrcLoc at,const char *p){
  while(*p==' '||*p=='\t')p++;
  const char *end=p+strspn(p,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._$");
  if(end==p||isdigit((unsigned char)*p)||(end==p+1&&*p=='.'))
    fe_error(at,"expected literal symbol in inline assembler symbol directive");
  while(*end==' '||*end=='\t')end++;
  return end;
}

/* Only lexically closed assembler macros in a non-executable side
   section are admitted. Their bodies are restricted to metadata directives;
   GAS still validates expansion and we still inspect the assembled ELF. */
static bool metadata_flags(const char *p){
  while(*p==' '||*p=='\t')p++;
  bool quote=*p=='"';if(quote)p++;
  p+=strspn(p,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._$");
  if(quote&&*p++!='"')return false;
  while(*p==' '||*p=='\t')p++;
  if(*p++!=',')return false;
  while(*p==' '||*p=='\t')p++;
  return !strncmp(p,"\"a\"",3)||!strncmp(p,"\"aw\"",4);
}
static const char *gas_identifier(const char *p){
  return p+strspn(p,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.$");
}

static const char *horizontal(const char *p){
  return p+strspn(p," \t");
}
/* APE uses one fixed-address instruction after declaring the very same
   link-time symbol weak. Insist on the entire two-statement fragment:
   no prefixes, local labels, macros, side sections, or data emitters.
   The optional decimal addend comes from the real integer i operand. */
static WeakMovabs weak_movabs(const char *text,unsigned reg,const AirCAsmOperand *immediate){
  WeakMovabs no={0};
  const char *p=horizontal(text);
  if(strncmp(p,".weak",5)||(p[5]!=' '&&p[5]!='\t'))return no;
  const char *symbol=horizontal(p+5);
  if(!*symbol||!strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_",*symbol))return no;
  const char *end=symbol+strspn(symbol,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
  size_t len=(size_t)(end-symbol);
  p=horizontal(end);
  if(*p!='\n')return no;
  p=horizontal(p+1);
  if(strncmp(p,"movabs",6)||(p[6]!=' '&&p[6]!='\t'))return no;
  p=horizontal(p+6);
  if(*p!='$')return no;
  p++;
  uint64_t addend=0;
  if(immediate){
    const char *digits=p+(*p=='-');
    if(!isdigit((unsigned char)*digits))return no;
    char *tail;
    errno=0;
    uintmax_t value=strtoumax(p,&tail,10);
    if(errno||*tail!='+'||value!=immediate_bits(immediate))return no;
    addend=(uint64_t)value;p=tail+1;
  }
  if(strncmp(p,symbol,len))return no;
  p=horizontal(p+len);
  if(*p!=',')return no;
  p=horizontal(p+1);
  if(*p!='%')return no;
  size_t width=strlen(names[reg][3]);
  if(strncmp(p+1,names[reg][3],width))return no;
  p+=width+1;
  if(p[strspn(p," \t\r\n")])return no;
  return (WeakMovabs){.symbol=fe_copy(symbol,len),.addend=addend,.reg=reg};
}

static bool verify_template(SrcLoc l,Text *t,const char *active,bool *symbols,unsigned *alignment) {
  /* Standalone measure and final in-place reassembly must have the same
   * width in the caller's code section. Alignment needs the actual entry
   * phase; balanced side sections are replayed independently. */
  unsigned depth=0;bool has_side=false;size_t symbol=0;
  bool metadata[32]={0},defining=false,called=false;
  const char *macro=NULL;size_t macro_len=0;
  bool aux_possible=t->goto_count&&strstr(t->s,".pushsection"),rx_push=false;
  const char *aux_begin=NULL,*aux_end=NULL;
  for(const char *p=t->s;*p;){
    while(*p && isspace((unsigned char)*p))p++;
    const char *operands=NULL,*statement=p;
    while(*p) {
      const char *q=p;
      while(isalnum((unsigned char)*q)||*q=='_'||*q=='.'||*q=='$')q++;
      if(q==p||*q!=':')break;
      p=q+1;
      while(*p==' '||*p=='\t')p++;
    }
    bool macro_statement=false;
    const char *directive=gas_identifier(p);
    size_t dn=(size_t)(directive-p);
    if((macro||token_is(p,dn,".macro"))&&p!=statement)
      fe_error(l,"inline GAS metadata macro may not define labels");
    if(token_is(p,dn,".macro")){
      if(!depth||!metadata[depth-1]||macro)
        fe_error(l,"inline GAS macro requires a closed non-executable metadata section");
      const char *q=directive;while(*q==' '||*q=='\t')q++;
      const char *end=gas_identifier(q);macro_len=(size_t)(end-q);
      if(!macro_len||!isalpha((unsigned char)*q))
        fe_error(l,"invalid inline GAS metadata macro name");
      macro=q;defining=true;called=false;macro_statement=true;
    }else if(defining){
      if(token_is(p,dn,".endm"))defining=false;
      else if(token_is(p,dn,".set")){
        const char *q=directive;while(*q==' '||*q=='\t')q++;
        if(q[0]!='.'||q[1]!='L'||!isalnum((unsigned char)q[2])||*directive_symbol(l,q)!=',')
          fe_error(l,"inline GAS metadata macro may only assign .L-local symbols");
      }else if(!token_is(p,dn,".irp")&&!token_is(p,dn,".endr")&&
               !token_is(p,dn,".ifc")&&!token_is(p,dn,".if")&&!token_is(p,dn,".endif")&&
               !token_is(p,dn,".else")&&!token_is(p,dn,".long")&&!token_is(p,dn,".error"))
        fe_error(l,"unsupported directive in inline GAS metadata macro");
      macro_statement=true;
    }else if(macro){
      if(token_is(p,dn,".purgem")){
        const char *q=directive;while(*q==' '||*q=='\t')q++;
        const char *end=gas_identifier(q);
        if(!called||(size_t)(end-q)!=macro_len||memcmp(q,macro,macro_len))
          fe_error(l,"inline GAS metadata macro must be invoked and purged locally");
        while(*end==' '||*end=='\t')end++;
        if(*end&&!strchr(";\n#",*end))fe_error(l,"invalid inline GAS macro purge");
        macro=NULL;
      }else if(dn==macro_len&&!memcmp(p,macro,macro_len)&&!called)called=true;
      else fe_error(l,"inline GAS metadata macro must be invoked and purged locally");
      macro_statement=true;
    }
    if(!macro_statement&&*p=='.'){
      const char *z=p+1;while(isalnum((unsigned char)*z)||*z=='_')z++;
      size_t n=z-p;
      if(depth&&(token_is(p,n,".byte")||token_is(p,n,".word")||
                 token_is(p,n,".short")||token_is(p,n,".long")||
                 token_is(p,n,".quad")||token_is(p,n,".2byte")||
                 token_is(p,n,".4byte")||token_is(p,n,".8byte")))
        operands=z;
      if(token_is(p,n,".pushsection")){
        if(!depth&&aux_possible)rx_push=aux_rx_push(z);
        side_section_name(l,z,active);
        if(depth==32)fe_error(l,"too many nested inline assembler sections");
        metadata[depth]=metadata_flags(z);depth++;has_side=true;
      }else if(token_is(p,n,".popsection")){
        if(!depth)fe_error(l,"unmatched inline assembler .popsection");
        if(depth==1&&aux_begin)aux_end=p;
        depth--;
      }else if(!depth&&code_align_name(p,n)){
        unsigned a=verify_code_align(l,p,n);
        if(a>*alignment)*alignment=a;
      }else if(token_is(p,n,".globl")||token_is(p,n,".global")||
               token_is(p,n,".weak")||token_is(p,n,".set")){
        /* These directives do not change instruction length. In particular
           .set aliases must neither assign dot nor use layout-dependent
           expressions. Re-emit even zero-byte symbol-only fragments. */
        const char *end=directive_symbol(l,z);
        if(token_is(p,n,".set")){
          if(*end!=',')fe_error(l,"expected two literal symbols in inline assembler alias");
          end=directive_symbol(l,end+1);
        }
        if(*end&&!strchr(";\n#",*end))fe_error(l,"invalid inline assembler symbol directive");
        *symbols=true;
      }else if(!((token_is(p,n,".ascii")||token_is(p,n,".asciz")||token_is(p,n,".byte")||
                  token_is(p,n,".long")||token_is(p,n,".word")||token_is(p,n,".quad")||
                  /* .skip/.zero emit an explicit byte count, not address-dependent padding. */
                  token_is(p,n,".skip")||token_is(p,n,".zero")) ||
                 (depth && (token_is(p,n,".short")||token_is(p,n,".string")||
                  token_is(p,n,".balign")||
                  token_is(p,n,".p2align")||token_is(p,n,".2byte")||
                  token_is(p,n,".4byte")||token_is(p,n,".8byte")))))
        fe_error(l,"unsupported directive in in-place assembler: %.*s",(int)n,p);
    }
    /* A symbolic substitution at precisely the literal near-call
       destination is safe in the main section (checked E8/PLT32 below)
       and in a balanced alternative section (reassembled in full). */
    const char *call_arg=macro_statement?NULL:find_direct_call(t,p,!depth);
    if(!depth&&aux_possible)find_local_jump(t,p);
    if(!depth&&!macro_statement)find_local_push(t,p);
    while(*p && *p!='\n' && *p!=';') {
      if(*p=='"'){p++;while(*p && *p!='"'){if(*p=='\\'&&p[1])p++;p++;}if(*p)p++;}
      else if(*p=='#'){while(*p&&*p!='\n')p++;break;}
      else p++;
    }
    while(symbol<t->nsymbols&&t->symbol_offsets[symbol]<(size_t)(p-t->s)){
      if((!call_arg||t->symbol_offsets[symbol]!=(size_t)(call_arg-t->s))&&
         (!operands||t->symbol_offsets[symbol]<(size_t)(operands-t->s)))
        fe_error(l,"symbolic asm immediate requires a side-section data directive");
      symbol++;
    }
    if(*p)p++;
    if(rx_push){aux_begin=p;rx_push=false;}
    if(aux_end){parse_aux_block(t,aux_begin,aux_end);aux_begin=aux_end=NULL;}
  }
  if(symbol!=t->nsymbols)fe_error(l,"symbolic asm immediate requires a side-section data directive");
  if(macro)fe_error(l,"unterminated inline GAS metadata macro");
  if(depth)fe_error(l,"unbalanced inline assembler .pushsection without .popsection");
  return has_side;
}
void fe_asm_write_native_text(FILE *out,const char *text){
  const char *last=text;
  for(const char *p=text;*p;){
    while(*p&&isspace((unsigned char)*p))++p;
    const char *q=p;
    while(*q){
      const char *r=q;
      while(isalnum((unsigned char)*r)||*r=='_'||*r=='.'||*r=='$')++r;
      if(r==q||*r!=':')break;
      q=r+1;while(*q==' '||*q=='\t')++q;
    }
    const char *end=gas_identifier(q);
    char mnemonic[16];
    size_t n=(size_t)(end-q);
    if(n&&n<sizeof mnemonic){
      memcpy(mnemonic,q,n);mnemonic[n]=0;
      const char *arg=end;while(*arg==' '||*arg=='\t')++arg;
      /* Dot +/- literal is already an explicitly selected displacement,
         and indirect branches have no relaxable displacement. */
      bool exact_dot=arg[0]=='.'&&(!arg[1]||arg[1]=='+'||arg[1]=='-'||
                     isspace((unsigned char)arg[1])||arg[1]==';'||arg[1]=='#');
      if(air_x64_direct_branch_has_near(mnemonic)&&*arg&&*arg!='*'&&!exact_dot){
        fwrite(last,1,(size_t)(q-last),out);
        fputs("{disp32} ",out);last=q;
      }
    }
    while(*p&&*p!='\n'&&*p!=';'){
      if(*p=='"'){++p;while(*p&&*p!='"'){if(*p=='\\'&&p[1])++p;++p;}if(*p)++p;}
      else if(*p=='#'){while(*p&&*p!='\n')++p;break;}
      else ++p;
    }
    if(*p)++p;
  }
  fputs(last,out);
}
static bool extent(size_t off,size_t n,size_t size){return off<=size && n<=size-off;}

typedef struct {
  Elf64_Shdr table,strings;
  const unsigned char *bytes;
} MeasuredSymbols;

static const char *measured_symbol(SrcLoc l,const MeasuredSymbols *m,size_t i,Elf64_Sym *sym){
  if(!m->table.sh_size||i>=m->table.sh_size/sizeof(*sym))
    fe_error(l,"invalid inline assembler symbol reference");
  memcpy(sym,m->bytes+m->table.sh_offset+i*sizeof(*sym),sizeof(*sym));
  const char *strings=(const char*)m->bytes+m->strings.sh_offset;
  if(sym->st_name>=m->strings.sh_size||
     !memchr(strings+sym->st_name,0,m->strings.sh_size-sym->st_name))
    fe_error(l,"invalid inline assembler symbol name");
  return strings+sym->st_name;
}
#include "asm_air_aux_elf.inc"

static MeasuredSymbols call_symbols(SrcLoc l,Text *t,const unsigned char *buf,size_t size,
                                    const Elf64_Ehdr *h,unsigned code_section){
  MeasuredSymbols m={.bytes=buf};
  for(unsigned j=0;j<h->e_shnum;j++){
    Elf64_Shdr sh;memcpy(&sh,buf+h->e_shoff+j*sizeof(sh),sizeof(sh));
    if(sh.sh_type!=SHT_SYMTAB)continue;
    if(m.table.sh_size||sh.sh_entsize!=sizeof(Elf64_Sym)||sh.sh_size%sizeof(Elf64_Sym)||
       !extent(sh.sh_offset,sh.sh_size,size)||sh.sh_link>=h->e_shnum)
      fe_error(l,"invalid inline assembler symbol table");
    m.table=sh;
    memcpy(&m.strings,buf+h->e_shoff+sh.sh_link*sizeof(sh),sizeof(sh));
    if(m.strings.sh_type!=SHT_STRTAB||!extent(m.strings.sh_offset,m.strings.sh_size,size))
      fe_error(l,"invalid inline assembler symbol string table");
  }
  for(unsigned i=0;i<t->goto_count;i++)t->successors[i]=UINT64_MAX;
  for(size_t i=0;i<m.table.sh_size/sizeof(Elf64_Sym);i++){
    Elf64_Sym sym;const char *name=measured_symbol(l,&m,i,&sym);
    capture_aux_symbol(l,t,name,sym,code_section);
    unsigned index;
    bool push=measure_marker_name(name,push_marker,&index);
    if(push||measure_marker_name(name,push_target_marker,&index)){
      if(index>=t->npushes||ELF64_ST_BIND(sym.st_info)!=STB_LOCAL||sym.st_shndx!=code_section)
        fe_error(l,"invalid inline assembler local push symbol");
      uint64_t *value=push?&t->pushes[index].address:&t->pushes[index].target;
      if(*value!=UINT64_MAX)fe_error(l,"duplicate inline assembler local push symbol");
      *value=sym.st_value;
    }
    if(strncmp(name,call_marker,sizeof(call_marker)-1))continue;
    const char *digits=name+sizeof(call_marker)-1;
    if(!isdigit((unsigned char)*digits))continue;
    char *end;unsigned long j=strtoul(digits,&end,10);
    if(*end||j>=t->ncalls||ELF64_ST_BIND(sym.st_info)!=STB_LOCAL||
       sym.st_shndx!=code_section||t->calls[j].address!=UINT64_MAX)
      fe_error(l,"invalid inline assembler call marker");
    t->calls[j].address=sym.st_value;
  }
  for(size_t i=0;i<t->ncalls;i++)
    if(t->calls[i].address==UINT64_MAX||(i&&t->calls[i].address<=t->calls[i-1].address))
      fe_error(l,"missing or nonmonotonic inline assembler call marker");
  return m;
}
static bool permitted_call_reloc(SrcLoc l,Text *t,const MeasuredSymbols *sym,
                                  const unsigned char *code,size_t length,Elf64_Rela r){
  if(ELF64_R_TYPE(r.r_info)!=R_X86_64_PLT32||r.r_addend!=-4||
     r.r_offset<1||!extent(r.r_offset,4,length)||code[r.r_offset-1]!=0xe8||
     memcmp(code+r.r_offset,"\0\0\0\0",4))return false;
  uint64_t address=r.r_offset-1;
  size_t lo=0,hi=t->ncalls;
  while(lo<hi){size_t mid=lo+(hi-lo)/2;if(t->calls[mid].address<address)lo=mid+1;else hi=mid;}
  if(lo==t->ncalls||t->calls[lo].address!=address||t->calls[lo].relocated)return false;
  CallSite *c=&t->calls[lo];
  Elf64_Sym target;
  const char *name=measured_symbol(l,sym,ELF64_R_SYM(r.r_info),&target);
  if(strlen(name)!=c->symbol_len||memcmp(name,c->symbol,c->symbol_len))return false;
  c->relocated=true;return true;
}

static bool permitted_local_push(SrcLoc l,Text *t,const MeasuredSymbols *m,
                                 unsigned section,const unsigned char *code,size_t len,Elf64_Rela r){
  if(ELF64_R_TYPE(r.r_info)!=R_X86_64_32S||r.r_addend<0||(uint64_t)r.r_addend>len||
     !r.r_offset||!extent(r.r_offset,4,len)||code[r.r_offset-1]!=0x68||
     memcmp(code+r.r_offset,"\0\0\0\0",4))return false;
  Elf64_Sym dst;(void)measured_symbol(l,m,ELF64_R_SYM(r.r_info),&dst);
  if(dst.st_shndx!=section||ELF64_ST_TYPE(dst.st_info)!=STT_SECTION||
     ELF64_ST_BIND(dst.st_info)!=STB_LOCAL||dst.st_value)return false;
  for(size_t i=0;i<t->npushes;i++){
    LocalPush *p=&t->pushes[i];
    if(!p->relocated&&p->address==r.r_offset-1&&p->target==(uint64_t)r.r_addend){
      p->relocated=true;return true;
    }
  }
  return false;
}

static void verify_weak_movabs(SrcLoc loc,WeakMovabs *m,const MeasuredSymbols *sym,
                               const unsigned char *code,size_t length,Elf64_Rela r){
  /* ELF RELA stores the addend outside .text. Compare the full instruction
     against IAS's ordinary MOVABS with a zero imm64, without asking IAS to
     resolve or admit this weak-symbol relocation. */
  const unsigned imm_size=8;
  const AssemblairInsn insn={.opcode=ASSEMBLAIR_MOVABS,.width=8,.count=2,.arg={
    {.kind=ASSEMBLAIR_REGISTER,.gpr={m->reg,8}},
    {.kind=ASSEMBLAIR_IMMEDIATE,.immediate=0}}};
  AirIasX64Insn expected;
  if(m->verified||ELF64_R_TYPE(r.r_info)!=R_X86_64_64||
     (uint64_t)r.r_addend!=m->addend||
     air_ias_x64_encode_typed(&insn,&expected)!=1||expected.fixup_kind!=AIR_X64_NO_FIXUP||
     expected.size<=imm_size||length!=expected.size||r.r_offset!=expected.size-imm_size||
     memcmp(code,expected.bytes,length))
    fe_error(loc,"invalid inline movabs instruction or immediate relocation");
  Elf64_Sym dst;
  const char *name=measured_symbol(loc,sym,ELF64_R_SYM(r.r_info),&dst);
  if(strcmp(name,m->symbol)||dst.st_shndx!=SHN_UNDEF||dst.st_value||dst.st_size||
     ELF64_ST_BIND(dst.st_info)!=STB_WEAK||ELF64_ST_TYPE(dst.st_info)!=STT_NOTYPE||
     ELF64_ST_VISIBILITY(dst.st_other)!=STV_DEFAULT)
    fe_error(loc,"inline movabs relocation must reference its exact undefined weak symbol");
  m->verified=true;
}

/* Measure the RIP-relative displacement with GAS, then leave relocation
   to final textual assembly in the caller's actual ELF section. Only
   accept PC32 references introduced by explicit %a symbolic operands. */
static bool permitted_address_reloc(SrcLoc l,const Text *t,const MeasuredSymbols *sym,
                                    const unsigned char *code,size_t length,Elf64_Rela r){
  if(ELF64_R_TYPE(r.r_info)!=R_X86_64_PC32||!r.r_offset||!extent(r.r_offset,4,length)||
     (code[r.r_offset-1]&0xc7)!=0x05|| /* RIP-relative ModRM, never a direct branch */
     memcmp(code+r.r_offset,"\0\0\0\0",4))return false;
  Elf64_Sym target;
  const char *name=measured_symbol(l,sym,ELF64_R_SYM(r.r_info),&target);
  for(size_t i=0;i<t->naddresses;i++){
    const AirCAsmOperand *o=t->addresses[i].operand;
    /* PC32 is relative to instruction end, which can include immediate
       bytes after the displacement. */
    uint64_t distance=(uint64_t)o->addend-(uint64_t)r.r_addend;
    if(distance>=4&&distance<=15&&!strcmp(name,o->symbol))return true;
  }
  return false;
}

static void measure(SrcLoc loc,AirCAsmPlan *plan,Text *t,unsigned phase){
  size_t size;unsigned char *buf;
#if !defined(__wasi__) && !defined(__EMSCRIPTEN__)
  const char *internal=getenv("AIRCC_INTERNAL_AS");
  if(!internal||strcmp(internal,"0")){
#else
  {
#endif
  char *asm_text=NULL;size_t asm_len=0;
  FILE *in=open_memstream(&asm_text,&asm_len);
  if(!in)fe_error(loc,"cannot stage inline assembler");
  write_measurement(in,t,phase);
  /* Match the final forward .set so GAS reserves a stable disp32. */
  for(unsigned j=0;j<t->nframe;j++)fprintf(in,".set %s,-4096\n",t->frame_symbols[j]);
  if(fclose(in)){free(asm_text);fe_error(loc,"cannot stage inline assembler");}
  FILE *asm_in=fmemopen(asm_text,asm_len,"rb");
  if(!asm_in){free(asm_text);fe_error(loc,"cannot stage inline assembler");}
  char *obj_text=NULL;size_t obj_len=0;
  FILE *out=open_memstream(&obj_text,&obj_len);
  if(!out){fclose(asm_in);free(asm_text);fe_error(loc,"cannot stage internal inline assembler");}
  char reason[512]={0};
  unsigned flags=AIR_IAS_FIXED_BRANCHES | (t->aux.present&&!t->aux.ambiguous&&t->njumps?AIR_IAS_KEEP_LOCALS:0);
  if(plan->has_side_section) flags|=AIR_IAS_MEASURE_SIDE_DATA;
  int status=air_ias_assemble(asm_in,out,loc.path?loc.path:"<inline assembly>",flags,reason,sizeof reason);
  int flush=fclose(out);
  fclose(asm_in);free(asm_text);
  if(status||flush){free(obj_text);fe_error(loc,"internal assembler rejected inline statement%s%s",*reason?": ":"",reason);}
  if(obj_len>16*1024*1024){free(obj_text);fe_error(loc,"invalid inline asm object size");}
  size=obj_len;buf=fe_alloc(size);
  if(size)memcpy(buf,obj_text,size);
  free(obj_text);
  }
#if !defined(__wasi__) && !defined(__EMSCRIPTEN__)
  else {
  char *path=staging_path("air-c23-inline");int fd=mkstemp(path);
  if(fd<0)fe_error(loc,"cannot create assembler object in %s",staging_dir());
  FILE *in=staging_file(loc);if(!in){close(fd);unlink(path);fe_error(loc,"cannot stage inline assembler");}
  write_measurement(in,t,phase);
  /* Match the final forward .set so GAS reserves a stable disp32. */
  for(unsigned j=0;j<t->nframe;j++)fprintf(in,".set %s,-4096\n",t->frame_symbols[j]);
  fflush(in);rewind(in);
    pid_t pid=fork();
    if(pid==0){
      if(dup2(fileno(in),STDIN_FILENO)<0)_exit(126);
      close(fd);const char *as=getenv("AIRCC_AS");if(!as||!*as)as="as";
      /* Capture the generated successor stubs as local ELF symbols only
         for a candidate auxiliary excursion. Marker bytes are never emitted. */
      if(t->aux.present&&!t->aux.ambiguous&&t->njumps)
        execlp(as,as,"--64","-L","-o",path,"-",(char*)NULL);
      else execlp(as,as,"--64","-o",path,"-",(char*)NULL);
      _exit(127);
    }
    int st=0;pid_t done;
    do{done=pid<0?-1:waitpid(pid,&st,0);}while(pid>=0 && done<0 && errno==EINTR);
    fclose(in);unlink(path);
    if(done<0||!WIFEXITED(st)||WEXITSTATUS(st)){close(fd);fe_error(loc,"GNU assembler rejected inline statement");}
  FILE *f=fdopen(fd,"rb");if(!f)fe_error(loc,"cannot read assembler object");
  if(fseek(f,0,SEEK_END))fe_error(loc,"cannot seek assembler object");
  long end=ftell(f);if(end<0||end>16*1024*1024)fe_error(loc,"invalid inline asm object size");
  size=(size_t)end;rewind(f);buf=fe_alloc(size);
  if(fread(buf,1,size,f)!=size)fe_error(loc,"cannot read assembler object");
  fclose(f);
  }
#endif
  Elf64_Ehdr h;if(size<sizeof h)fe_error(loc,"truncated assembler ELF");memcpy(&h,buf,sizeof h);
  if(memcmp(h.e_ident,ELFMAG,SELFMAG) || h.e_ident[EI_CLASS]!=ELFCLASS64 ||
     h.e_ident[EI_DATA]!=ELFDATA2LSB || h.e_machine!=EM_X86_64 || h.e_type!=ET_REL ||
     h.e_shentsize!=sizeof(Elf64_Shdr) || h.e_shstrndx>=h.e_shnum ||
     !extent(h.e_shoff,(size_t)h.e_shnum*sizeof(Elf64_Shdr),size))fe_error(loc,"unexpected inline assembler object format");
  Elf64_Shdr names;memcpy(&names,buf+h.e_shoff+h.e_shstrndx*sizeof names,sizeof names);
  if(!extent(names.sh_offset,names.sh_size,size))fe_error(loc,"invalid assembler sections");
  bool found=false;for(unsigned i=0;i<h.e_shnum;i++){
    Elf64_Shdr sh;memcpy(&sh,buf+h.e_shoff+i*sizeof sh,sizeof sh);
    if(sh.sh_name>=names.sh_size)fe_error(loc,"invalid assembler section name");
    const char *name=(const char*)buf+names.sh_offset+sh.sh_name;
    if(!memchr(name,0,names.sh_size-sh.sh_name))fe_error(loc,"unterminated section name");
    if((sh.sh_type==SHT_REL||sh.sh_type==SHT_RELA) && sh.sh_size){
      if(sh.sh_info>=h.e_shnum)fe_error(loc,"inline assembler relocation has invalid target section");
      Elf64_Shdr target;memcpy(&target,buf+h.e_shoff+sh.sh_info*sizeof target,sizeof target);
      if(target.sh_name>=names.sh_size || !memchr(buf+names.sh_offset+target.sh_name,0,names.sh_size-target.sh_name))
        fe_error(loc,"invalid name for inline assembler relocation target");
      const char *to=(const char*)buf+names.sh_offset+target.sh_name;
      if(!strcmp(to,".text")){
        if((!t->ncalls&&!t->naddresses&&!t->njumps&&!t->npushes&&!t->movabs.symbol)||
           sh.sh_type!=SHT_RELA||sh.sh_entsize!=sizeof(Elf64_Rela)||
           sh.sh_size%sizeof(Elf64_Rela)||!extent(sh.sh_offset,sh.sh_size,size)||
           !extent(target.sh_offset,target.sh_size,size))
          fe_error(loc,"relocations in measured inline assembler code require an exact direct call or verified local auxiliary jump");
        MeasuredSymbols sym=call_symbols(loc,t,buf,size,&h,sh.sh_info);
        Elf64_Shdr link; if(sh.sh_link>=h.e_shnum)fe_error(loc,"invalid inline assembler relocation symbol table");
        memcpy(&link,buf+h.e_shoff+sh.sh_link*sizeof link,sizeof link);
        if(link.sh_type!=SHT_SYMTAB||link.sh_offset!=sym.table.sh_offset)
          fe_error(loc,"invalid inline assembler relocation symbol table");
        if(t->movabs.symbol&&sh.sh_size!=sizeof(Elf64_Rela))
          fe_error(loc,"inline movabs requires exactly one immediate relocation");
        for(size_t k=0;k<sh.sh_size;k+=sizeof(Elf64_Rela)){
          Elf64_Rela r;memcpy(&r,buf+sh.sh_offset+k,sizeof r);
          if(t->movabs.symbol){
            verify_weak_movabs(loc,&t->movabs,&sym,buf+target.sh_offset,target.sh_size,r);
            continue;
          }
          if(!permitted_call_reloc(loc,t,&sym,buf+target.sh_offset,target.sh_size,r)&&
             !permitted_local_jump(loc,t,&sym,size,&h,sh.sh_info,buf+target.sh_offset,target.sh_size,r)&&
             !permitted_local_push(loc,t,&sym,sh.sh_info,buf+target.sh_offset,target.sh_size,r)&&
             !permitted_address_reloc(loc,t,&sym,buf+target.sh_offset,target.sh_size,r))
            fe_error(loc,"relocations in measured inline assembler code require an exact direct call or verified local auxiliary jump");
        }
      }else if(!plan->has_side_section)
        fe_error(loc,"relocations in measured inline assembler code are not supported");
    }
    if(!strcmp(name,".text")){
      if(sh.sh_size<phase||sh.sh_size-phase>32768||!extent(sh.sh_offset,sh.sh_size,size))
        fe_error(loc,"invalid asm text size");
      if(t->movabs.symbol&&(found||phase||sh.sh_size!=10||sh.sh_type!=SHT_PROGBITS||
         (sh.sh_flags&(SHF_ALLOC|SHF_EXECINSTR))!=(SHF_ALLOC|SHF_EXECINSTR)))
        fe_error(loc,"inline movabs text must contain only one 10-byte instruction");
      found=true;plan->bytes=buf+sh.sh_offset+phase;plan->length=sh.sh_size-phase;
    }
    else if(!plan->has_side_section && (sh.sh_flags&SHF_ALLOC) && sh.sh_size && !(sh.sh_type==SHT_NOTE && !strcmp(name,".note.gnu.property")))fe_error(loc,"inline assembler generated another section");
  }
  if(!found)fe_error(loc,"inline assembler lacks .text");
  if(t->movabs.symbol&&!t->movabs.verified)
    fe_error(loc,"inline movabs is missing its verified weak-symbol relocation");
}
void fe_asm_measure_at(const AirCAsmPlan *plan,size_t function_offset,
  const unsigned char **bytes,unsigned *length){
  const Text *pending=plan->measurement;
  if(!pending)fe_error((SrcLoc){0},"no pending inline asm phase measurement");
  /* Relocation validation records resolved addresses in the measurement.
     Keep its source data immutable if AIR retries native layout. */
  Text t=*pending;AirCAsmPlan result=*plan;
  if(t.ncalls){
    t.calls=fe_alloc(t.ncalls*sizeof(*t.calls));
    memcpy(t.calls,pending->calls,t.ncalls*sizeof(*t.calls));
  }
  if(t.npushes){
    t.pushes=fe_alloc(t.npushes*sizeof(*t.pushes));
    memcpy(t.pushes,pending->pushes,t.npushes*sizeof(*t.pushes));
  }
  if(t.njumps){
    t.jumps=fe_alloc(t.njumps*sizeof(*t.jumps));
    memcpy(t.jumps,pending->jumps,t.njumps*sizeof(*t.jumps));
  }
  measure(t.loc,&result,&t,(unsigned)(function_offset&(plan->code_alignment-1)));
  *bytes=result.bytes;*length=(unsigned)result.length;
}
static unsigned named_label(SrcLoc at,const char **pp,const Strs *labels) {
  const char *name=*pp+1,*end=strchr(name,']');
  if(!end)fe_error(at,"unterminated symbolic asm goto label");
  for(size_t n=0;n<labels->len;n++)
    if(strlen(labels->data[n])==(size_t)(end-name)&&!memcmp(labels->data[n],name,(size_t)(end-name))){
      *pp=end+1;return (unsigned)n;
    }
  fe_error(at,"unknown asm goto label '%.*s'",(int)(end-name),name);
}
static unsigned goto_label(SrcLoc at,const char **pp,const Strs *labels,unsigned first) {
  if(!labels->len)fe_error(at,"asm label reference requires asm goto");
  if(**pp=='[')return named_label(at,pp,labels);
  unsigned i=asm_decimal(at,pp);
  if(i<first || i-first>=labels->len)fe_error(at,"asm goto label index out of bounds");
  return i-first;
}
static unsigned template_operand(SrcLoc loc,const char **p,const AirCAsmOperand *ops,
                                 unsigned n,const unsigned *hidden,unsigned nhidden){
  if(**p=='[')return operand_index(loc,p,ops,n);
  unsigned j=asm_decimal(loc,p);
  if(j<n)return j;
  if(j-n>=nhidden)fe_error(loc,"asm operand index out of bounds");
  return hidden[j-n];
}
static void bind_input_home(SrcLoc at,const AirCAsmOperand *ops,unsigned i,
                            int reg,int *incoming){
  int prior=incoming[reg];
  if(prior>=0){
    const AirCAsmOperand *a=&ops[prior],*b=&ops[i];
    if(!((a->object&&a->object==b->object)||(a->integer_const&&b->integer_const&&
       immediate_bits(a)==immediate_bits(b))))
      fe_error(at,"different simultaneous asm inputs require register '%s'",names[reg][3]);
  }else incoming[reg]=(int)i;
}
static int choose_successor_pin(SrcLoc at,unsigned *used,unsigned avoid) {
  /* No input/output needs these registers. The prologue saves the pin and
     only the raw fragment writes it, so the C ABI value is restored on return. */
  for(int r=15;r>=12;r--)if(!((*used|avoid)&(1u<<r))){
    *used|=1u<<r;return r;
  }
  return fresh(at,used,avoid);
}
AirCAsmPlan fe_asm_plan(SrcLoc loc,const char *pattern,bool extended,const AirCAsmOperand *ops,unsigned n,const Strs *clobbers,const Strs *labels,unsigned site_id,const char *active_section,bool fixed_address,bool spelling_only) {
  AirCAsmPlan plan={.nops=n,.successor_pin=-1};
  unsigned hidden[AIR_ASM_MAX_OPS],nhidden=0;
  bool high[AIR_ASM_MAX_OPS]={0},mentioned[AIR_ASM_MAX_OPS]={0};
  if(labels->len>AIR_ASM_MAX_OPS)fe_error(loc,"too many asm goto successors");
  if(n>AIR_ASM_MAX_OPS)fe_error(loc,"too many asm operands");
  unsigned avoid=0,clob=0,used=0,nxmm=0;
  int real[AIR_ASM_MAX_OPS],requested[AIR_ASM_MAX_OPS],swapped[16],owner[16],incoming[16];
  for(unsigned j=0;j<16;j++)swapped[j]=owner[j]=incoming[j]=-1;
  for(size_t j=0;j<clobbers->len;j++) {
    const char *s=clobbers->data[j];
    /* Every x64 AIR_RAW_ASM function has an allocated frame, even a
       leaf; operand homes/spills never occupy the red zone below RSP.
       The raw memory/scheduling barrier is retained for this clobber. */
    if(!strcmp(s,"memory")){plan.memory_clobber=true;continue;}
    if(!strcmp(s,"cc")||!strcmp(s,"flags")){plan.flags_clobber=true;continue;}
    if(!strcmp(s,"redzone"))continue;
    if(asm_non_gpr_clobber(s))continue;
    int r=register_id(s);if(r<0||r==4||r==5)fe_error(loc,"unsupported asm clobber '%s'",s);
    clob|=1u<<r;
  }
  avoid=clob;
  for(unsigned i=0;i<n;i++)if(ops[i].constraint[0]=='+')hidden[nhidden++]=i;
  if(extended)for(const char *p=pattern;*p;){
    if(*p++!='%')continue;
    if(*p&&strchr("%{|}=",*p)){p++;continue;}
    char mod=0;if(isalpha((unsigned char)*p))mod=*p++;
    if(mod=='l'){(void)goto_label(loc,&p,labels,n+nhidden);continue;}
    unsigned i=template_operand(loc,&p,ops,n,hidden,nhidden);
    mentioned[i]=true;
    if(mod=='h')high[i]=true;
  }
  for(unsigned i=0;i<n;i++)if(high[i]&&!ops[i].output){
    const char *c=ops[i].constraint;
    if(isdigit((unsigned char)*c)||*c=='[')high[operand_index(loc,&c,ops,n)]=true;
  }
  /* A legacy high-byte register cannot be encoded next to any operand that
     needs a REX prefix. GCC therefore keeps every operand of an asm that
     prints %h in the legacy a/b/c/d registers; do the same and reject when
     more independent homes are required than those four registers provide. */
  bool legacy_only=false;
  for(unsigned i=0;i<n;i++)if(high[i])legacy_only=true;
  for(unsigned i=0;i<n;i++) {
    const char *fixed=ops[i].fixed_register;
    if(fe_asm_flag_constraint(ops[i].constraint)){requested[i]=-1;continue;}
    requested[i]=fixed?register_id(fixed):-1;
    if(fixed&&(requested[i]<0||requested[i]==4||requested[i]==5))
      fe_error(loc,"unsupported fixed local register '%s'",fixed);
    if(fixed)avoid|=1u<<requested[i];
    const char *c=ops[i].constraint;
    for(;*c;c++){int r=fixed_reg(*c);if(r>=0)avoid|=1u<<r;}
  }
  /* A fixed local can be the input of a matching constraint. In that
     case the output must use the same architectural register. */
  for(unsigned i=0;i<n;i++)if(requested[i]>=0&&!ops[i].output){
    const char *c=ops[i].constraint;
    if(isdigit((unsigned char)*c)||*c=='['){
      unsigned output=operand_index(loc,&c,ops,n);
      if(*c||output>=i||!ops[output].output)fe_error(loc,"invalid tied asm constraint");
      if(requested[output]>=0&&requested[output]!=requested[i])
        fe_error(loc,"fixed local register conflicts with its tied output");
      requested[output]=requested[i];
    }
  }
  for(unsigned i=0;i<n;i++) {
    const AirCAsmOperand *o=ops+i;AirCAsmBinding *b=&plan.operands[i];b->pin=-1;real[i]=-1;
    const char *c=o->constraint;bool plus=false;
    if(fe_asm_flag_constraint(c)){
      b->setcc=flag_mnemonic(loc,c+4,false);
      if(!o->output||!o->addressable||!o->integer_type||!o->bits||o->bits>64||!o->frame_symbol)
        fe_error(loc,"invalid type for 'asm' flag output");
      if(o->stack_pointer)fe_error(loc,"reserved stack register is not an 'asm' flag output");
      b->loc=ASM_FLAG;
      continue;
    }
    if(o->stack_pointer){
      /* A '+r' operand is the GNU/Kbuild balanced-stack convention. Do not
         make RSP allocatable, stage it through a GPR, or write it afterward. */
      if(legacy_only)fe_error(loc,"asm using %%h cannot use the reserved stack register");
      b->loc=ASM_REGISTER;real[i]=4;
      continue;
    }
    if(o->frame_symbol){
      if(strcmp(c,"=m")||!o->output||high[i])fe_error(loc,"unsupported asm frame memory constraint");
      b->loc=ASM_FRAME_MEMORY;continue;
    }
    if(o->symbol){
      if(strcmp(c,"i")||o->output||high[i])fe_error(loc,"unsupported symbolic asm constraint");
      b->loc=ASM_SYMBOL;continue;
    }
    if(o->vector_xmm){
      /* Only the SysV backend's two reserved XMM scratch registers are
         used here. Pass the object address in a regular asm pin; keep
         all 16-byte moves inside the raw fragment's scheduling barrier. */
      if(labels->len||requested[i]>=0||nxmm==2|| (o->output&&!o->addressable))
        fe_error(loc,"unsupported 128-bit XMM inline asm operands");
      b->loc=ASM_XMM_VECTOR;b->load_input=true;
      b->xmm=14+nxmm++;b->pin=fresh(loc,&used,avoid);real[i]=b->pin;
      continue;
    }

    if(o->output) {
      if(*c=='&')c++; /* GCC accepts &= as well as =& */
      if(*c!='+' && *c!='=')fe_error(loc,"invalid asm output constraint");
      plus=*c=='+';c++;
      if(*c=='&')c++;
    }
    if(isdigit((unsigned char)*c)||*c=='['){
      unsigned other=operand_index(loc,&c,ops,n);
      if(*c || o->output || other>=i || !ops[other].output || plan.operands[other].loc!=ASM_REGISTER)
        fe_error(loc,"invalid tied asm constraint");
      if(ops[other].stack_pointer)
        fe_error(loc,"cannot load a tied input into the reserved stack register");
      if(requested[i]>=0&&requested[i]!=real[other])fe_error(loc,"fixed local register conflicts with its tied output");
      b->loc=ASM_REGISTER;b->pin=plan.operands[other].pin;real[i]=real[other];b->load_input=true;
      /* A match shares the physical GPR, not the C width. The input
         load still uses its own full width; output writeback truncates
         to the output object (e.g. kernel get_user's RAX in/EAX out). */
      bind_input_home(loc,ops,i,real[i],incoming);continue;
    }
    bool reg=false,mem=false,imm=false,addr=false;int fixed=-1;
    bool legacy_high=high[i];
    for(;*c;c++){
      if(*c=='r'||*c=='q')reg=true;
      else if(*c=='Q'){reg=true;legacy_high=true;}
      else if(*c=='m'||*c=='o')mem=true;
      else if(*c=='p')addr=true;
      else if(strchr("inIJKLMNeZ",*c))imm|=immediate_fits(o,*c);
      else if(*c=='g'){reg=mem=true;imm|=immediate_fits(o,'g');}
      else if(fixed_reg(*c)>=0){if(fixed>=0)fe_error(loc,"multiple fixed register alternatives unsupported");fixed=fixed_reg(*c);reg=true;}
      else fe_error(loc,"unsupported asm constraint '%s'",o->constraint);
    }
    if(requested[i]>=0){
      if(!reg||!o->bits||o->bits>64||(fixed>=0&&fixed!=requested[i]))
        fe_error(loc,"fixed local register '%s' does not satisfy asm constraint '%s'",
                 names[requested[i]][3],o->constraint);
      fixed=requested[i];b->loc=ASM_REGISTER;
    }else if(!o->output&&imm&&!high[i])b->loc=ASM_IMMEDIATE;
    else if(!o->output&&addr&&!high[i]&&o->bits==64)b->loc=ASM_ADDRESS;
    else if(reg&&o->bits<=64&&o->bits)b->loc=ASM_REGISTER;
    else if(mem&&o->addressable&&!high[i])b->loc=ASM_MEMORY;
    else fe_error(loc,"cannot satisfy asm constraint '%s'",o->constraint);
    if(b->loc==ASM_IMMEDIATE)continue;
    if(b->loc==ASM_REGISTER&&legacy_high){
      if(fixed<0){
        for(int r=0;r<4;r++)if(!(avoid&(1u<<r))){fixed=r;avoid|=1u<<r;break;}
        if(fixed<0)fe_error(loc,"no available legacy high-byte asm register");
      }else if(fixed>3)fe_error(loc,"high-byte asm operand requires a legacy a/b/c/d register");
    }else if(legacy_only&&(b->loc==ASM_REGISTER||b->loc==ASM_MEMORY||b->loc==ASM_ADDRESS)){
      /* Every register that the authored instruction can name has to stay
         legacy-encodable while a high-byte operand is present. */
      if(fixed<0){
        for(int r=0;r<4;r++)if(!(avoid&(1u<<r))){fixed=r;avoid|=1u<<r;break;}
        if(fixed<0)fe_error(loc,"asm using %%h needs more legacy a/b/c/d register homes than supported");
      }else if(fixed>3)fe_error(loc,"asm using %%h requires every operand in a legacy a/b/c/d register");
    }
    b->load_input=b->loc==ASM_MEMORY || !o->output || plus;
    b->read_output=b->loc==ASM_REGISTER && o->output;
    /* An unconstrained input not printed in the template still has to be
       evaluated and staged. Prefer a same-width write-only output as its
       home, as GCC normally does at -O0. Its declared output begins only
       after all inputs have been consumed; early-clobber and read/write
       outputs are never eligible. No ABI-specific register is required. */
    if(fixed<0&&b->loc==ASM_REGISTER&&!o->output&&!mentioned[i]&&
       !legacy_high&&!strcmp(o->constraint,"r")){
      for(unsigned j=0;j<i;j++){
        int r=real[j];
        const char *out=ops[j].constraint;
        if(!plan.operands[j].read_output||r<0||out[0]!='='||out[1]=='&'||
           ops[j].bits!=o->bits||incoming[r]>=0)continue;
        bool later_uses_register=false;
        for(unsigned k=i+1;k<n;k++){
          const char *next=ops[k].constraint;
          if(ops[k].output)continue;
          if(requested[k]==r){later_uses_register=true;break;}
          if(isdigit((unsigned char)*next)||*next=='['){
            if(operand_index(loc,&next,ops,n)==j){later_uses_register=true;break;}
          }else{
            for(;*next;next++)if(fixed_reg(*next)==r){later_uses_register=true;break;}
          }
          if(later_uses_register)break;
        }
        if(later_uses_register)continue;
        b->pin=plan.operands[j].pin;real[i]=r;
        bind_input_home(loc,ops,i,r,incoming);
        break;
      }
      if(real[i]>=0)continue;
    }
    if(fixed>=0){
      if(clob&(1u<<fixed))fe_error(loc,"overlapping fixed asm register '%s'",names[fixed][3]);
      int j=owner[fixed];
      if(j>=0){
        if(o->output||(ops[j].output&&ops[j].constraint[1]=='&'))
          fe_error(loc,"overlapping fixed asm register '%s'",names[fixed][3]);
        /* A write-only, non-early output may reuse an explicitly fixed
           input register. Do not require a numeric tie for patterns such
           as x86 MUL with separate '=a' result and 'a' input. */
        b->pin=plan.operands[j].pin;
      }else{
        /* A fixed register in the ordinary scratch pool can be its own
           pin. Consuming another home here unnecessarily halves the space
           for common string instructions that already require RSI/RDI. */
        if(scratch_home(fixed)){
          b->pin=fixed;used|=1u<<fixed;
        }else{
          b->pin=fresh(loc,&used,avoid);
          swapped[fixed]=b->pin;
        }
        owner[fixed]=(int)i;
      }
      real[i]=fixed;
    }else{
      b->pin=fresh(loc,&used,avoid);real[i]=b->pin;
    }
    if(b->loc==ASM_REGISTER&&b->load_input)bind_input_home(loc,ops,i,real[i],incoming);
  }
  /* Reserve authored callee-save registers across the function, so AIR's
     prologue/epilogue preserves their incoming ABI values and allocation
     never places live C state in them. In particular, do not park the
     original value in a volatile scratch register across a raw call.
     The backend keeps the caller's callee-saved value separate from
     the mutable pin home used by AIR_PIN_SET. */
  const unsigned callee_save=(1u<<3)|(15u<<12);
  used|=clob&callee_save;
  unsigned callee_in=0,callee_out=0;
  for(unsigned i=0;i<n;i++)if(real[i]>=0 && swapped[real[i]]>=0){
    unsigned bit=(1u<<real[i])&callee_save;
    used|=bit;
    if(plan.operands[i].load_input)callee_in|=bit;
    if(plan.operands[i].read_output)callee_out|=bit;
  }
  if(n+nhidden+labels->len>AIR_ASM_MAX_OPS)
    fe_error(loc,"too many asm operands including tied inputs and labels");
  if(labels->len)plan.successor_pin=choose_successor_pin(loc,&used,avoid);
  plan.pin_mask=used;
  Text t={.loc=loc,.site_id=site_id,.goto_count=(unsigned)labels->len};
  for(unsigned j=0;j<n;j++)if(ops[j].frame_symbol)t.frame_symbols[t.nframe++]=ops[j].frame_symbol;
  for(unsigned r=0;r<16;r++)if(swapped[r]>=0){
    unsigned bit=1u<<r;
    /* Source pins and all direct/fixed destinations are disjoint, so this
       is a parallel transfer without needing a cycle-breaking temporary. */
    if(callee_in&bit)print(&t,"movq %%%s, %%%s\n",names[swapped[r]][3],names[r][3]);
    else if(!(callee_save&bit))print(&t,"xchgq %%%s, %%%s\n",names[swapped[r]][3],names[r][3]);
  }
  for(unsigned j=0;j<n;j++)if(plan.operands[j].loc==ASM_XMM_VECTOR&&
       (!ops[j].output||ops[j].constraint[0]=='+'))
    xmm_move(&t,ops+j,real[j],plan.operands[j].xmm,false);
  if(!extended)append(&t,pattern,strlen(pattern));
  else for(const char *p=pattern;*p;){
    if(*p!='%'){append(&t,p++,1);continue;}
    p++;
    if(*p && strchr("%{|}",*p)){append(&t,p++,1);continue;}
    if(*p=='='){print(&t,"%u",site_id);p++;continue;}
    char mod=0;if(isalpha((unsigned char)*p))mod=*p++;
    if(mod=='l'){
      unsigned j=goto_label(loc,&p,labels,n+nhidden);
      print(&t,".Lair_c23_asm_goto_%u_%u",site_id,j+1);
      continue;
    }
    unsigned j=template_operand(loc,&p,ops,n,hidden,nhidden);
    render_operand(&t,ops+j,&plan.operands[j],real[j],mod,p);
  }
  if(labels->len){
    /* All exits go through the same restoration and output writeback.
       MOV (unlike XOR) does not modify flags left by the authored assembly. */
    for(unsigned j=0;j<=labels->len;j++){
      if(j)print(&t,"\n.Lair_c23_asm_goto_%u_%u:",site_id,j);
      print(&t,"\nmovl $%u, %%%s",j,names[plan.successor_pin][2]);
      if(j<labels->len)print(&t,"\njmp .Lair_c23_asm_done_%u",site_id);
    }
    print(&t,"\n.Lair_c23_asm_done_%u:\n",site_id);
  }
  for(unsigned j=0;j<n;j++)if(plan.operands[j].loc==ASM_XMM_VECTOR&&ops[j].output)
    xmm_move(&t,ops+j,real[j],plan.operands[j].xmm,true);
  for(unsigned j=0;j<n;j++)if(plan.operands[j].loc==ASM_FLAG){
    if(!plan.cfi_text)plan.cfi_text=t.s?fe_copy(t.s,t.len):"";
    /* The capture is independent of GPR allocation, and SETcc itself does
       not modify flags. Generated asm-goto successor stubs reach this
       common point using only MOV and JMP, preserving the per-edge flags. */
    print(&t,"\n%s %s(%%rbp)\n",plan.operands[j].setcc,ops[j].frame_symbol);
  }
  for(int r=15;r>=0;r--)if(swapped[r]>=0){
    unsigned bit=1u<<r;
    if(callee_out&bit)print(&t,"\nmovq %%%s, %%%s",names[r][3],names[swapped[r]][3]);
    else if(!(callee_save&bit))print(&t,"\nxchgq %%%s, %%%s",names[swapped[r]][3],names[r][3]);
  }
  plan.text=t.s?t.s:"";
  if(*plan.text){
    plan.has_side_section=verify_template(loc,&t,active_section,&plan.has_symbol_directive,&plan.code_alignment);
    if(extended&&(n==1||n==2)&&!clobbers->len&&!labels->len&&
       ops[0].output&&!strcmp(ops[0].constraint,"=r")&&ops[0].bits==64&&
       plan.operands[0].loc==ASM_REGISTER&&real[0]>=0&&real[0]!=4&&real[0]!=5&&
       (n==1||(!ops[1].output&&!strcmp(ops[1].constraint,"i")&&
               ops[1].integer_const&&plan.operands[1].loc==ASM_IMMEDIATE))){
      t.movabs=weak_movabs(t.s,(unsigned)real[0],n==2?ops+1:NULL);
      if(t.movabs.symbol&&!fixed_address)
        fe_error(loc,"inline movabs weak address requires non-PIC fixed-address code");
    }
    if(!spelling_only){
      if(plan.code_alignment>1){
        if(t.naddresses){
          AirCAsmOperand *keep=fe_alloc(n*sizeof(*keep));memcpy(keep,ops,n*sizeof(*keep));
          for(size_t j=0;j<t.naddresses;j++)t.addresses[j].operand=keep+(t.addresses[j].operand-ops);
          if(t.aux.test_operand)t.aux.test_operand=keep+(t.aux.test_operand-ops);
        }
        Text *pending=fe_alloc(sizeof(*pending));*pending=t;plan.measurement=pending;
      }else measure(loc,&plan,&t,0);
    }
  }
  return plan;
}

/* The operand binding is the native allocator's declaration of physical
 * values; it alone cannot establish the effects of hidden instructions.
 * Reuse the canonical Assemblair checker on the entire measured fragment,
 * including generated operand setup/restoration text. A rejected fragment
 * is still legal legacy GNU asm; never upgrade it from a partial proof. */
bool fe_asm_publish_contract(const AirCAsmPlan *p,const AirCAsmOperand *ops,
                             const Strs *clobbers,AirRawAsm *raw){
  if(!p||!raw||!clobbers||p->nops>AIR_ASM_MAX_OPS||(p->nops&&!ops)||
     p->length>512||!p->text||strlen(p->text)>4096||
     p->has_side_section||p->has_symbol_directive||p->measurement||
     p->successor_pin>=0||p->code_alignment>1||raw->contract||raw->x64_fragment||
     p->bytes!=raw->bytes||p->length!=raw->len) return false;
  AssemblairContract c={.flags_writes=ASSEMBLAIR_STATUS_FLAGS,.flow=ASSEMBLAIR_FLOW_NEXT};
  if(raw->memory&AIR_ASM_MEMORY_READ)c.memory|=ASSEMBLAIR_MEMORY_READ;
  if(raw->memory&AIR_ASM_MEMORY_WRITE)c.memory|=ASSEMBLAIR_MEMORY_WRITE;
  for(size_t j=0;j<clobbers->len;j++){
    const char *name=clobbers->data[j];
    if(!strcmp(name,"memory")||!strcmp(name,"cc")||!strcmp(name,"flags"))continue;
    int r=register_id(name);
    /* Mask/x87/SIMD/status/red-zone clobbers do not qualify for the
       positive GPR-only proof, even if the spelling does not use them. */
    if(r<0||r==4||r==5)return false;
    c.gpr_clobbers|=(uint16_t)(1u<<r);
  }
  for(unsigned j=0;j<p->nops;j++){
    const AirCAsmBinding *b=&p->operands[j];
    const AirCAsmOperand *o=ops+j;
    if(b->loc==ASM_IMMEDIATE)continue;
    if(b->loc!=ASM_REGISTER&&b->loc!=ASM_ADDRESS&&b->loc!=ASM_MEMORY)return false;
    if(b->pin<0||b->pin>=16||b->pin==4||b->pin==5||
       !(p->pin_mask&(1u<<b->pin))||o->stack_pointer)return false;
    if(b->loc==ASM_REGISTER&&(o->bits!=32&&o->bits!=64))return false;
    uint16_t bit=(uint16_t)(1u<<b->pin);
    if(b->load_input)c.gpr_inputs|=bit;
    if(b->read_output)c.gpr_outputs|=bit;
    /* Empty GNU compiler guards preserve the actual incoming value in a
       read/write pin. Keep both PIN_SET and PIN_GET and the raw node: no
       source identity propagation or compiler barrier is removed. */
    if(!p->length&&b->loc==ASM_REGISTER&&b->load_input&&b->read_output&&
       o->constraint&&o->constraint[0]=='+') c.gpr_passthrough|=bit;
  }
  AssemblairContractSummary summary;
  if(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,p->text,p->bytes,p->length,&c,&summary,NULL)
       !=ASSEMBLAIR_CONTRACT_OK||!summary.gpr_only)return false;
  /* Explicit declarations remain conservative even when the actual bytes
     use less. All bindings stay pinned exactly as in the original path.
     The positive GPR-only proof also licenses skipping the native emitter's
     AVX-to-legacy-SSE transition at this raw block, so upper YMM/ZMM values
     can stay live in the unaffected vector registers. */
  raw->gpr_inputs=c.gpr_inputs;
  raw->gpr_outputs=c.gpr_outputs;
  raw->gpr_clobbers=c.gpr_clobbers;
  raw->gpr_pinned=(uint16_t)p->pin_mask;
  raw->flags_read=summary.flags_read_before_write;
  raw->flags_written|=summary.flags_written;
  raw->contract=AIR_ASM_CONTRACT_GPR_ONLY;
  return true;
}
