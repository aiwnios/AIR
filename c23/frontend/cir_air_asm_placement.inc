/* Whole-function symbol facts for the bounded GNU inline assembly stream.
   This does not discover hidden C jumps; those must already be explicit CIR
   control-flow edges. It only normalizes raw data/address references. */
typedef struct {
  const CirAsm *asm_info;
  SrcLoc loc;
  const char *text,*measurement;
} PlacementFragment;
typedef struct AsmPlacement {
  PlacementFragment *items;
  size_t len;
  bool requires_verification;
} AsmPlacement;
typedef struct {
  char *s;size_t len,cap;
} PlacementText;
typedef struct {
  const char *source,*end,*label,*rhs;
  size_t label_len,rhs_len;
  unsigned number;
  size_t fragment;
  int64_t bias;
  bool set_directive;
  enum {AP_OTHER,AP_NUMBER,AP_NAMED,AP_ASSIGN,AP_BAD_ASSIGN,AP_ABSOLUTE} kind;
  const char *anchor;
} PlacementLine;

static void place_write(PlacementText *o,const char *p,size_t n){
  if(n>1u<<20||o->len>(1u<<20)-n)fe_error((SrcLoc){0},"inline asm placement text too large");
  if(o->len+n+1>o->cap){
    size_t cap=(o->len+n+32)*2;char *next=fe_alloc(cap);
    if(o->len)memcpy(next,o->s,o->len);
    o->s=next;o->cap=cap;
  }
  memcpy(o->s+o->len,p,n);o->len+=n;o->s[o->len]=0;
}
static void place_string(PlacementText *o,const char *s){place_write(o,s,strlen(s));}
static void place_both(PlacementText *out,PlacementText *measure,const char *p,size_t n){
  place_write(out,p,n);place_write(measure,p,n);
}
static const char *place_space(const char *p,const char *end){
  while(p<end&&(*p==' '||*p=='\t'||*p=='\r'))p++;
  return p;
}
static bool place_eq(const char *p,size_t n,const char *name){
  return strlen(name)==n&&!memcmp(name,p,n);
}
static bool place_ident(unsigned char c){return isalnum(c)||c=='_'||c=='.'||c=='$';}
static const char *place_end(const char *p){
  while(*p&&*p!='\n'&&*p!=';'){
    if(*p=='#'){while(*p&&*p!='\n')p++;break;}
    if(*p=='"'){
      p++;while(*p&&*p!='"'){if(*p=='\\'&&p[1])p++;p++;}
      if(*p)p++;
    }else p++;
  }
  return p;
}
static const char *place_code_end(const char *p,const char *end){
  const char *q=p;
  while(q<end){
    if(*q=='#'){end=q;break;}
    if(*q=='"'){
      q++;while(q<end&&*q!='"'){if(*q=='\\'&&q+1<end)q++;q++;}
      if(q<end)q++;
    }else q++;
  }
  while(end>p&&(end[-1]==' '||end[-1]=='\t'||end[-1]=='\r'))end--;
  return end;
}
static bool place_uint(const char **p,const char *end,unsigned *v){
  if(*p==end||!isdigit((unsigned char)**p))return false;
  unsigned n=0;
  do{
    if(n>(UINT_MAX-9u)/10u)return false;
    n=n*10u+(unsigned)(*(*p)++-'0');
  }while(*p<end&&isdigit((unsigned char)**p));
  *v=n;return true;
}
static bool place_directive(const char *p,const char *end,const char *name){
  size_t n=strlen(name);return (size_t)(end-p)>=n&&!memcmp(p,name,n)&&
    (p+n==end||!place_ident((unsigned char)p[n]));
}
static bool place_offset(const char *p,const char *end,int64_t *out){
  p=place_space(p,end);if(p==end)return true;
  bool negative=*p=='-';if(!negative&&*p!='+')return false;
  p=place_space(p+1,end);
  unsigned base=10;
  if(p<end&&*p=='0'){
    base=8;
    if(end-p>1&&(p[1]=='x'||p[1]=='X')){base=16;p+=2;}
  }
  uint64_t value=0;const char *begin=p;
  for(;p<end;p++){
    unsigned char c=(unsigned char)*p;
    unsigned digit=c>='0'&&c<='9'?c-'0':
      c>='a'&&c<='f'?c-'a'+10u:c>='A'&&c<='F'?c-'A'+10u:UINT_MAX;
    if(digit>=base)break;
    value=value*base+digit;
    if(value>(uint64_t)INT32_MAX+(unsigned)negative)return false;
  }
  if(p==begin||place_space(p,end)!=end)return false;
  *out=negative?-(int64_t)value:(int64_t)value;
  return true;
}
static void place_bias(PlacementText *o,int64_t bias){
  if(bias){
    char buf[32];snprintf(buf,sizeof buf,"%+lld",(long long)bias);
    place_string(o,buf);
  }
}
static void place_collect_line(PlacementLine *line){
  const char *p=place_space(line->source,line->end),*end=place_code_end(p,line->end);
  if(p==end)return;
  const char *q=p;
  if(place_uint(&q,end,&line->number)){
    if(q<end&&*q==':'){line->kind=AP_NUMBER;line->label=p;line->label_len=(size_t)(q-p);}
    return;
  }
  bool set=place_directive(p,end,".set");
  if(set)p=place_space(p+4,end);
  if(p==end||(!isalpha((unsigned char)*p)&&*p!='_'))return;
  q=p;while(q<end&&place_ident((unsigned char)*q))q++;
  const char *last=q;
  if(!set&&q<end&&*q==':'){
    line->kind=AP_NAMED;line->label=p;line->label_len=(size_t)(q-p);return;
  }
  q=place_space(q,end);
  if(q==end||*q!=(set?',':'='))return;
  line->set_directive=set;
  line->label=p;line->label_len=(size_t)(last-p);
  const char *rhs=place_space(q+1,end);q=rhs;
  if(q==end)return;
  if(isdigit((unsigned char)*q)||*q=='-'||*q=='+'){
    /* Absolute assembler assignment (foo = 123): a plain symbol value, not
       a function-local location snapshot. Leave the statement untouched. */
    int64_t absolute;
    if(place_offset(q,end,&absolute))line->kind=AP_ABSOLUTE;
    return;
  }
  line->kind=AP_BAD_ASSIGN;
  if(!isalpha((unsigned char)*q)&&*q!='_'&&*q!='.')return;
  while(q<end&&place_ident((unsigned char)*q))q++;
  if(rhs==q||!place_offset(q,end,&line->bias))return;
  line->kind=AP_ASSIGN;
  line->rhs=rhs;line->rhs_len=(size_t)(q-rhs);
}
static int place_fragment_order(const void *a,const void *b){
  unsigned x=((const PlacementFragment*)a)->asm_info->serial;
  unsigned y=((const PlacementFragment*)b)->asm_info->serial;
  return (x>y)-(x<y);
}
/* CirAsm serials are unique per assembly TU, so this is a total order. */
#include "air/sort.h"
static inline int place_fragment_less(PlacementFragment a,PlacementFragment b){
  return a.asm_info->serial<b.asm_info->serial;
}
AIR_DEFINE_SORT(place_fragment_sort,PlacementFragment,place_fragment_less)
static char *place_anchor(unsigned serial,size_t line){
  char *name=fe_alloc(80);snprintf(name,80,".Lair_c23_asm_scope_%u_%zu",serial,line);
  return name;
}
static const PlacementLine *place_named(const PlacementLine *lines,size_t n,size_t use,
                                         const char *p,size_t len,bool forward_ok){
  for(size_t i=use;i-- >0;)if((lines[i].kind==AP_ASSIGN||lines[i].kind==AP_NAMED)&&
      lines[i].label_len==len&&!memcmp(lines[i].label,p,len))return &lines[i];
  if(forward_ok)for(size_t i=use+1;i<n;i++)if((lines[i].kind==AP_ASSIGN||lines[i].kind==AP_NAMED)&&
      lines[i].label_len==len&&!memcmp(lines[i].label,p,len))return &lines[i];
  return NULL;
}
static const PlacementLine *place_numeric(const PlacementLine *lines,size_t n,size_t use,
                                           unsigned number,bool forward){
  if(forward){
    for(size_t i=use+1;i<n;i++)
      if(lines[i].kind==AP_NUMBER&&lines[i].number==number)return &lines[i];
  }else for(size_t i=use+1;i-- >0;)
    if(lines[i].kind==AP_NUMBER&&lines[i].number==number)return &lines[i];
  return NULL;
}
static const PlacementLine *place_ref(const PlacementLine *lines,size_t n,size_t use,
                                       const char *p,const char *end,const char **next){
  const char *q=p;unsigned number;
  if(place_uint(&q,end,&number)){
    if(q<end&&(*q=='b'||*q=='f')&&(q+1==end||!place_ident((unsigned char)q[1]))){
      *next=q+1;return place_numeric(lines,n,use,number,*q=='f');
    }
    return NULL;
  }
  while(q<end&&place_ident((unsigned char)*q))q++;
  if(q==p)return NULL;
  *next=q;return place_named(lines,n,use,p,(size_t)(q-p),true);
}
static bool place_read_reg32(const char *p,const char *end){
  if(p==end||*p++!='%')return false;
  if(p<end&&*p=='%')p++;
  static const char *const regs[]={"eax","ecx","edx","ebx","esp","ebp","esi","edi",
    "r8d","r9d","r10d","r11d","r12d","r13d","r14d","r15d"};
  for(size_t i=0;i<sizeof regs/sizeof regs[0];i++)
    if(place_eq(p,(size_t)(end-p),regs[i]))return true;
  return false;
}
static bool place_known_branches(const PlacementLine *lines,size_t n,size_t i){
  const char *p=place_space(lines[i].source,lines[i].end);
  if(lines[i].kind==AP_NUMBER||lines[i].kind==AP_NAMED)p=place_space(lines[i].label+lines[i].label_len+1,lines[i].end);
  const char *end=place_code_end(p,lines[i].end),*q=p;
  while(q<end&&isalpha((unsigned char)*q))q++;
  if(q==p||(*p!='j'&&!place_eq(p,(size_t)(q-p),"call")&&!place_eq(p,(size_t)(q-p),"callq")))return true;
  q=place_space(q,end);
  const char *next=q;
  const PlacementLine *r=place_ref(lines,n,i,q,end,&next);
  /* Native asm goto or explicit CIR control flow owns every inter-fragment
     control edge; this pass must not create one by assigning a branch target. */
  return !r||r->fragment==lines[i].fragment;
}
static bool place_reference(const PlacementLine *lines,size_t n,size_t i,const char *p,
                             const char *end,PlacementText *out,PlacementText *measure){
  const char *q=p;
  while(q<end&&isalpha((unsigned char)*q))q++;
  if(q==p)return false;
  bool mov=place_eq(p,(size_t)(q-p),"mov")||place_eq(p,(size_t)(q-p),"movl");
  bool rip=mov||place_eq(p,(size_t)(q-p),"movq")||place_eq(p,(size_t)(q-p),"lea")||
           place_eq(p,(size_t)(q-p),"leal")||place_eq(p,(size_t)(q-p),"leaq")||
           place_eq(p,(size_t)(q-p),"add")||place_eq(p,(size_t)(q-p),"addl")||
           place_eq(p,(size_t)(q-p),"addq");
  if(!rip)return false;
  q=place_space(q,end);
  if(q==end)return false;
  const char *head=q;
  const bool immediate=*q=='$';if(immediate)q++;
  const char *next=q;const PlacementLine *a=place_ref(lines,n,i,q,end,&next);
  if(!a||!a->anchor)return false;
  if(immediate){
    if(!mov||next==end||*next!='-')return false;
    const char *tail=next+1;
    const PlacementLine *b=place_ref(lines,n,i,tail,end,&tail);
    if(!b||!b->anchor)return false;
    tail=place_space(tail,end);
    if(tail==end||*tail!=','||!place_read_reg32(place_space(tail+1,end),end))return false;
    /* This x86 mov form always carries an imm32. The final assembler
       resolves the section-relative difference; measure only its width. */
    place_both(out,measure,p,(size_t)(head-p));
    place_string(out,"$");place_string(out,a->anchor);place_string(out,"-");place_string(out,b->anchor);
    place_bias(out,a->bias-b->bias);
    place_string(measure,"$0");
    place_both(out,measure,tail,(size_t)(end-tail));return true;
  }
  if(((size_t)(end-next)<6||memcmp(next,"(%rip)",6))&&
     ((size_t)(end-next)<7||memcmp(next,"(%%rip)",7)))return false;
  /* The disp32 width is unconditional in x86-64 RIP-addressing mode. */
  place_both(out,measure,p,(size_t)(head-p));
  place_string(out,a->anchor);place_bias(out,a->bias);place_string(measure,"0");
  place_both(out,measure,next,(size_t)(end-next));return true;
}
static bool place_selector(const char *p,const char *end,const char *directive){
  return place_eq(p,(size_t)(end-p),directive);
}
static bool place_numeric_spelling(const char *p,const char *end,const char **next,
                                   unsigned *number,bool *forward){
  const char *q=p;
  if(!place_uint(&q,end,number)||q==end||(*q!='f'&&*q!='b'))return false;
  if(q+1<end&&place_ident((unsigned char)q[1]))return false;
  *next=q+1;*forward=*q=='f';return true;
}
static bool place_candidate(const CirAsm *a,bool *forced){
  bool possible=false;
  for(const char *p=a->text;*p;){
    const char *end=place_end(p),*q=place_space(p,end),*cend=place_code_end(q,end);
    PlacementLine line={.source=p,.end=end};place_collect_line(&line);
    if((line.kind==AP_ASSIGN&&(!line.set_directive||place_eq(line.rhs,line.rhs_len,".")))||
       (line.kind==AP_BAD_ASSIGN&&!line.set_directive)||
       place_selector(q,cend,".text")||
       place_selector(q,cend,".data")||place_selector(q,cend,".previous")){
      *forced=true;return true;
    }
    for(const char *v=q;v<cend;v++){
      if(!isdigit((unsigned char)*v)||(v>q&&place_ident((unsigned char)v[-1])&&v[-1]!='$'))continue;
      const char *r=v;unsigned number;bool forward;
      if(place_numeric_spelling(v,cend,&r,&number,&forward)&&
         r<cend&&(*r=='-'||*r=='(')){possible=true;break;}
    }
    p=*end?end+1:end;
  }
  return possible;
}
static bool has_cross_numeric(const PlacementLine *lines,size_t n){
  for(size_t i=0;i<n;i++){
    const char *p=lines[i].source,*end=place_code_end(p,lines[i].end);
    for(const char *q=p;q<end;q++){
      if(!isdigit((unsigned char)*q)||(q>p&&place_ident((unsigned char)q[-1])&&q[-1]!='$'))continue;
      const char *after=q;unsigned number;bool forward;
      if(!place_numeric_spelling(q,end,&after,&number,&forward))continue;
      const PlacementLine *target=place_numeric(lines,n,i,number,forward);
      if(target&&target->fragment!=lines[i].fragment)return true;
      q=after-1;
    }
  }
  return false;
}
static bool place_exported(const PlacementLine *lines,size_t n,const PlacementLine *named){
  for(size_t i=0;i<n;i++){
    const char *p=place_space(lines[i].source,lines[i].end),*end=place_code_end(p,lines[i].end);
    if(place_directive(p,end,".weak"))p+=5;
    else if(place_directive(p,end,".global"))p+=7;
    else if(place_directive(p,end,".globl"))p+=6;
    else continue;
    p=place_space(p,end);
    if(named->label_len==(size_t)(end-p)&&!memcmp(p,named->label,named->label_len))return true;
  }
  return false;
}
static AsmPlacement *construct_placement(const CirFn *f){
  size_t nf=0,nl=0;bool candidate=false,forced=false;
  for(size_t k=0;k<f->len;k++)for(size_t j=0;j<f->blocks[k].len;j++){
    const CirInst *i=&f->blocks[k].inst[j];
    if(i->op!=CIR_ASM)continue;
    nf++;candidate|=place_candidate(i->asm_data,&forced);
  }
  if(!candidate)return NULL;
  AsmPlacement *map=fe_alloc(sizeof(*map));
  *map=(AsmPlacement){.items=fe_alloc(nf*sizeof(*map->items)),.len=nf};
  size_t next=0;
  for(size_t k=0;k<f->len;k++)for(size_t j=0;j<f->blocks[k].len;j++){
    const CirInst *i=&f->blocks[k].inst[j];
    if(i->op!=CIR_ASM)continue;
    map->items[next++]=(PlacementFragment){.asm_info=i->asm_data,.loc=i->loc};
    for(const char *p=i->asm_data->text;*p;){const char *e=place_end(p);nl++;p=*e?e+1:e;}
  }
  place_fragment_sort(map->items,nf);
  PlacementLine *lines=fe_alloc(nl*sizeof(*lines));next=0;
  for(size_t j=0;j<nf;j++){
    for(const char *p=map->items[j].asm_info->text;*p;){
      const char *e=place_end(p);
      lines[next]=(PlacementLine){.source=p,.end=e,.fragment=j};
      place_collect_line(&lines[next]);
      if(lines[next].kind==AP_NUMBER||lines[next].kind==AP_NAMED||
         (lines[next].kind==AP_ASSIGN&&place_eq(lines[next].rhs,lines[next].rhs_len,".")))
        lines[next].anchor=place_anchor(map->items[j].asm_info->serial,next);
      next++;p=*e?e+1:e;
    }
  }
  if(!forced&&!has_cross_numeric(lines,nl))return NULL;
  for(size_t j=0;j<nl;j++)if(lines[j].kind==AP_BAD_ASSIGN&&
      (!lines[j].set_directive||place_named(lines,nl,j,lines[j].label,lines[j].label_len,true)))
    fe_error(map->items[lines[j].fragment].loc,
      "unsupported inline asm location snapshot expression");
  for(size_t j=0;j<nl;j++)if(lines[j].kind==AP_ASSIGN&&!lines[j].anchor){
    const PlacementLine *rhs=place_named(lines,j,j,lines[j].rhs,lines[j].rhs_len,false);
    if(!rhs||!rhs->anchor){
      /* Real assembler linkage aliases (for example .weak + .set)
         are not C-function-local location snapshots. Leave them to the
         existing independently verified ELF directive path. */
      if(lines[j].set_directive){
        if(place_named(lines,nl,j,lines[j].label,lines[j].label_len,true))
          fe_error(map->items[lines[j].fragment].loc,
            "cannot rebind a local inline asm snapshot to a nonlocal symbol");
        lines[j].kind=AP_OTHER;continue;
      }
      fe_error(map->items[lines[j].fragment].loc,"inline asm symbol assignment requires a prior local definition");
    }
    lines[j].anchor=rhs->anchor;
    lines[j].bias+=rhs->bias;
    if(lines[j].bias<INT32_MIN||lines[j].bias>INT32_MAX)
      fe_error(map->items[lines[j].fragment].loc,"inline asm symbol addend is out of range");
  }
  for(size_t j=0;j<nl;j++)if(lines[j].kind==AP_ASSIGN&&place_exported(lines,nl,&lines[j]))
    fe_error(map->items[lines[j].fragment].loc,
      "cannot export a function-local inline asm location snapshot");
  next=0;
  for(size_t j=0;j<nf;j++){
    PlacementFragment *frag=&map->items[j];PlacementText out={0},measure={0};
    bool side=false;unsigned explicit_depth=0;
    while(next<nl&&lines[next].fragment==j){
      size_t i=next++;const PlacementLine *line=&lines[i];
      const char *p=place_space(line->source,line->end);
      const char *end=place_code_end(p,line->end);
      if(line->kind==AP_ASSIGN){
        if(place_eq(line->rhs,line->rhs_len,".")){
          place_both(&out,&measure,line->anchor,strlen(line->anchor));
          place_both(&out,&measure,":",1);
        }
      }else if(place_selector(p,end,".text")){
        if(side||explicit_depth||(f->section&&strcmp(f->section,".text"))||f->retain)
          fe_error(frag->loc,"inline asm .text cannot switch away from its measured function section");
      }else if(place_selector(p,end,".data")){
        if(side||explicit_depth)fe_error(frag->loc,"nested implicit inline assembler .data switch");
        static const char push[]=".pushsection .data";
        place_both(&out,&measure,push,sizeof(push)-1);side=true;
      }else if(place_selector(p,end,".previous")){
        if(!side||explicit_depth)fe_error(frag->loc,"unpaired inline asm .previous");
        static const char pop[]=".popsection";
        place_both(&out,&measure,pop,sizeof(pop)-1);side=false;
      }else{
        if(place_directive(p,end,".pushsection"))explicit_depth++;
        if(place_directive(p,end,".popsection")&&explicit_depth)explicit_depth--;
        if(!place_known_branches(lines,nl,i))
          fe_error(frag->loc,"cross-statement asm transfer requires an explicit C CFG edge");
        if(line->kind==AP_NUMBER||line->kind==AP_NAMED){
          const char *q=line->label+line->label_len+1;
          place_both(&out,&measure,p,(size_t)(q-p)); /* retain ordinary local branches */
          place_both(&out,&measure," ",1);
          place_both(&out,&measure,line->anchor,strlen(line->anchor));
          place_both(&out,&measure,": ",2);
          p=place_space(q,end);
        }
        if(place_directive(p,end,".int")){
          place_both(&out,&measure,".long",5);p+=4;
        }
        if(!place_reference(lines,nl,i,p,end,&out,&measure))
          place_both(&out,&measure,p,(size_t)(end-p));
      }
      /* Retain original statement separators, never replicate assembler
         comments into another logical statement. */
      if(*line->end)place_both(&out,&measure,line->end,1);
    }
    if(side)fe_error(frag->loc,"inline asm .data requires a same-statement .previous");
    frag->text=out.s?out.s:"";
    if(strcmp(frag->text,measure.s?measure.s:"")){
      frag->measurement=measure.s?measure.s:"";
      map->requires_verification=true;
    }
  }
  return map;
}
static const PlacementFragment *find_placement(const AsmPlacement *m,const CirAsm *a){
  if(!m)return NULL;
  size_t lo=0,hi=m->len;
  while(lo<hi){
    size_t mid=lo+(hi-lo)/2;
    if(m->items[mid].asm_info->serial<a->serial)lo=mid+1;else hi=mid;
  }
  if(lo<m->len&&m->items[lo].asm_info==a)return &m->items[lo];
  fe_error((SrcLoc){0},"lost inline assembler fragment identity");
}
