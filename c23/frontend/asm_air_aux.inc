/* A bounded, executable asm-goto auxiliary block, not a general relocated
   assembly control-flow graph. Statements are audited again against ELF. */
static const char local_jump_marker[]="__air_c23_measure_local_jmp_";
static const char aux_marker[]="__air_c23_measure_aux_";

static const char *aux_hspace(const char *p){
  while(*p==' '||*p=='\t')p++;
  return p;
}
static const char *aux_next(const char *p,const char *limit){
  while(p<limit){
    if(isspace((unsigned char)*p)||*p==';'){p++;continue;}
    if(*p=='#'){while(p<limit&&*p!='\n')p++;continue;}
    break;
  }
  return p;
}
static bool aux_end_stmt(const char *p){
  p=aux_hspace(p);return !*p||strchr(";\n#",*p)!=NULL;
}
static bool aux_mnemonic(const char **p,const char *name){
  size_t n=strlen(name);
  if(strncmp(*p,name,n)||((*p)[n]!=' '&&(*p)[n]!='\t'))return false;
  *p=aux_hspace(*p+n);return true;
}
static bool aux_number(const char **p,unsigned *out){
  const char *s=*p;if(!isdigit((unsigned char)*s))return false;
  unsigned n=0;
  do{
    if(n>(UINT_MAX-9u)/10u)return false;
    n=n*10u+(unsigned)(*s++-'0');
  }while(isdigit((unsigned char)*s));
  *p=s;*out=n;return true;
}
static bool aux_rx_push(const char *p){
  p=aux_hspace(p);
  bool quoted=*p=='"';if(quoted)p++;
  size_t n=strspn(p,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._$");
  if(!n||(quoted&&p[n]!='"'))return false;
  p=aux_hspace(p+n+quoted);
  if(*p!=',')return false;
  p=aux_hspace(p+1);
  if(strncmp(p,"\"ax\"",4))return false;
  p=aux_hspace(p+4);
  if(*p==','){
    p=aux_hspace(p+1);if(strncmp(p,"@progbits",9))return false;p+=9;
  }
  return aux_end_stmt(p);
}
static void find_local_jump(Text *t,const char *p){
  const char *arg=p;unsigned label;
  if(!aux_mnemonic(&arg,"jmp")||!aux_number(&arg,&label)||
     (*arg!='f'&&*arg!='b')||!aux_end_stmt(arg+1))return;
  if(t->njumps==t->jump_cap){
    size_t cap=t->jump_cap?t->jump_cap*2:4;
    LocalJump *next=fe_alloc(cap*sizeof(*next));
    if(t->njumps)memcpy(next,t->jumps,t->njumps*sizeof(*next));
    t->jumps=next;t->jump_cap=cap;
  }
  t->jumps[t->njumps++]=(LocalJump){.offset=(size_t)(p-t->s),.label=label,
    .forward=*arg=='f',.address=UINT64_MAX};
}
static bool aux_exit(Text *t,const char *p,unsigned *ordinal){
  char label[64];
  int n=snprintf(label,sizeof label,".Lair_c23_asm_goto_%u_",t->site_id);
  if(n<0||(size_t)n>=sizeof label||strncmp(p,label,(size_t)n))return false;
  p+=n;
  return aux_number(&p,ordinal)&&*ordinal&&*ordinal<=t->goto_count&&aux_end_stmt(p);
}
static void parse_aux_block(Text *t,const char *begin,const char *end){
  AuxSite a={0};
  for(unsigned i=0;i<4;i++){a.spelling[i]=SIZE_MAX;a.address[i]=UINT64_MAX;}
  const char *p=aux_next(begin,end);
  if(!aux_number(&p,&a.label)||*p!=':')return;
  p=aux_next(p+1,end);
  a.spelling[AUX_ENTRY]=(size_t)(p-t->s);
  const char *q=p;
  if(aux_mnemonic(&q,"testb")){
    /* Only the predictable immediate + typed RIP-memory TEST form;
       machine bytes and that exact operand relocation are checked below. */
    if(*q!='$')return;
    while(q<end&&!strchr(";\n#",*q))q++;
    const char *stmt_end=q;
    for(size_t i=0;i<t->naddresses;i++){
      size_t off=t->addresses[i].offset;
      if(off>(size_t)(p-t->s)&&off<(size_t)(stmt_end-t->s)){
        if(a.test_operand)return;
        a.test_operand=t->addresses[i].operand;
      }
    }
    if(!a.test_operand)return;
    p=aux_next(q,end);q=p;
    if(aux_mnemonic(&q,"jnz")||aux_mnemonic(&q,"jne"))a.condition=0x85;
    else if(aux_mnemonic(&q,"jz")||aux_mnemonic(&q,"je"))a.condition=0x84;
    else return;
    if(!aux_exit(t,q,&a.yes))return;
    a.spelling[AUX_COND]=(size_t)(p-t->s);
    while(q<end&&!strchr(";\n#",*q))q++;
    p=aux_next(q,end);
  }
  q=p;
  if(!aux_mnemonic(&q,"jmp")||!aux_exit(t,q,&a.no))return;
  a.spelling[AUX_JMP]=(size_t)(p-t->s);
  while(q<end&&!strchr(";\n#",*q))q++;
  if(aux_next(q,end)!=end)return;
  a.spelling[AUX_END]=(size_t)(end-t->s);
  if(t->aux.present)t->aux.ambiguous=true;
  else{a.present=true;t->aux=a;}
}

typedef struct {size_t pos,index;const char *prefix;} AsmMarker;
static int marker_order(const void *x,const void *y){
  size_t a=((const AsmMarker*)x)->pos,b=((const AsmMarker*)y)->pos;
  return (a>b)-(a<b);
}
/* marker_order compares only pos, so equal-position markers were ordered
 * arbitrarily by qsort. The generated sort is stable and keeps their
 * insertion order (calls, pushes, jumps, aux), which is deterministic. */
#include "air/sort.h"
static inline int marker_less(AsmMarker x,AsmMarker y){return marker_order(&x,&y)<0;}
AIR_DEFINE_SORT(marker_sort,AsmMarker,marker_less)
static void write_measurement(FILE *out,const Text *t,unsigned phase){
  bool aux=t->aux.present&&!t->aux.ambiguous&&t->njumps!=0;
  size_t cap=t->ncalls+t->npushes+(aux?t->njumps+4:0),n=0;
  AsmMarker *m=cap?fe_alloc(cap*sizeof(*m)):NULL;
  for(size_t i=0;i<t->ncalls;i++)m[n++]=(AsmMarker){t->calls[i].source_offset,i,call_marker};
  for(size_t i=0;i<t->npushes;i++)m[n++]=(AsmMarker){t->pushes[i].offset,i,push_marker};
  if(aux){
    for(size_t i=0;i<t->njumps;i++)m[n++]=(AsmMarker){t->jumps[i].offset,i,local_jump_marker};
    for(unsigned i=0;i<4;i++)if(t->aux.spelling[i]!=SIZE_MAX)
      m[n++]=(AsmMarker){t->aux.spelling[i],i,aux_marker};
  }
  if(n)marker_sort(m,n);
  fputs(".text\n",out);
  if(phase)fprintf(out,".space %u,0x90\n",phase);
  size_t written=0;
  for(size_t i=0;i<n;i++){
    fwrite(t->s+written,1,m[i].pos-written,out);
    fprintf(out,"%s%zu:\n",m[i].prefix,m[i].index);
    if(m[i].prefix==push_marker){
      const LocalPush *p=&t->pushes[m[i].index];
      fprintf(out,".set %s%zu,%u%c\n",push_target_marker,m[i].index,p->label,p->direction);
    }
    written=m[i].pos;
  }
  fprintf(out,"%s\n",t->s+written);
}
