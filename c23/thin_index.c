#include "thin_index.h"
#include "lto_protocol.h"
#include "air/sort.h"
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Build one read-only index. Keep wire slices into the module buffers and
 * emit only referenced recipes: no CIR instances or unrelated bodies pass
 * from the index into a backend. The backend validates typed recipe opcodes
 * and call-site signatures before expansion. */
typedef struct { const unsigned char *p; unsigned n; } Name;
typedef struct { Name name; size_t unit; const unsigned char *record; size_t bytes; bool recipe; } Def;
typedef struct { unsigned char *buf; Name *refs; size_t nrefs,cap; } Module;
typedef struct { Def *defs; size_t ndefs,cap; char *err; size_t errcap; } Index;

static int report(Index *x,const char *fmt,...) {
  if(x->errcap){va_list ap;va_start(ap,fmt);vsnprintf(x->err,x->errcap,fmt,ap);va_end(ap);}
  return -1;
}
static int compare_name(Name a,Name b) {
  int d=memcmp(a.p,b.p,a.n<b.n?a.n:b.n);
  return d?d:(a.n>b.n)-(a.n<b.n);
}
static int by_name(const void *a,const void *b) {
  return compare_name(((const Def *)a)->name,((const Def *)b)->name);
}
/* Ambiguous duplicate names are rejected right after the sort. */
static inline int thin_def_less(Def a,Def b){return compare_name(a.name,b.name)<0;}
AIR_DEFINE_SORT(thin_def_sort,Def,thin_def_less)
static bool valid_name(Name k) {
  for(unsigned i=0;i<k.n;++i){unsigned c=k.p[i];
    if(c!='_'&&!(c>='a'&&c<='z')&&!(c>='A'&&c<='Z')&&!(i&&c>='0'&&c<='9'))return false;
  }
  return k.n&&k.n<=AIR_C23_LTO_NAME;
}
static void *grow(void *p,size_t *cap,size_t count,size_t item) {
  if(count<*cap)return p;
  size_t next=*cap?*cap*2:16;
  if(next<*cap||next>SIZE_MAX/item)return NULL;
  void *q=realloc(p,next*item);
  if(q)*cap=next;
  return q;
}
static int parse(Index *x,Module *m,size_t unit,const char *path) {
  FILE *f=fopen(path,"rb");
  if(!f)return report(x,"cannot open AIR ThinLTO summary: %s",path);
  long len=-1;
  if(!fseek(f,0,SEEK_END))len=ftell(f);
  if(len<0||len>AIR_C23_LTO_FILE||fseek(f,0,SEEK_SET)){fclose(f);goto bad;}
  if(!(m->buf=malloc((size_t)len+1))){fclose(f);goto oom;}
  bool ok=fread(m->buf,1,(size_t)len,f)==(size_t)len&&fgetc(f)==EOF&&!ferror(f);
  if(fclose(f)||!ok)goto bad;
  const unsigned char *p=m->buf,*end=p+len;
  if(len<(long)sizeof AIR_C23_THIN_MAGIC||memcmp(p,AIR_C23_THIN_MAGIC,sizeof AIR_C23_THIN_MAGIC))goto bad;
  p+=sizeof AIR_C23_THIN_MAGIC;
  size_t defs=0,recipes=0;
  while(p<end&&*p){
    const unsigned char *start=p;unsigned n=*p++;
    Name name={p,n};
    if((size_t)(end-p)<n+2||!valid_name(name)||++defs>AIR_C23_LTO_DEFS)goto bad;
    p+=n;unsigned sig=p[0]+((unsigned)p[1]<<8);p+=2;
    if(sig){
      if(++recipes>AIR_C23_LTO_RECIPES||end-p<2||sig>=0x8000)goto bad;
      unsigned nargs=0;
      for(unsigned s=sig;s;s>>=3){if(!(s&7)||(s&7)==7)goto bad;++nargs;}
      unsigned steps=*p++,result=*p++;
      if(steps>AIR_C23_LTO_STEPS||!result||result>nargs-1+steps||(size_t)(end-p)<12u*steps)goto bad;
      p+=12u*steps;
    }
    Def *v=grow(x->defs,&x->cap,x->ndefs,sizeof(*x->defs));
    if(!v)goto oom;
    x->defs=v;
    x->defs[x->ndefs++]=(Def){name,unit,start,(size_t)(p-start),sig!=0};
  }
  if(p==end)goto bad;
  ++p;
  while(p<end&&*p){
    unsigned n=*p++;Name k={p,n};
    if((size_t)(end-p)<n||!valid_name(k)||m->nrefs>=AIR_C23_THIN_REFS||
       (m->nrefs&&compare_name(m->refs[m->nrefs-1],k)>=0))goto bad;
    Name *v=grow(m->refs,&m->cap,m->nrefs,sizeof(*m->refs));
    if(!v)goto oom;
    m->refs=v;
    m->refs[m->nrefs++]=k;p+=n;
  }
  if(p==end||++p!=end)goto bad;
  return 0;
bad:return report(x,"invalid AIR ThinLTO summary: %s",path);
oom:return report(x,"cannot allocate AIR ThinLTO link index");
}

static int project(Index *x,const Module *m,size_t unit,const char *path,unsigned *count) {
  FILE *f=fopen(path,"wb");
  if(!f)return report(x,"cannot create AIR ThinLTO import plan: %s",path);
  unsigned selected=0;
  bool ok=fwrite(AIR_C23_LTO_MAGIC,1,sizeof AIR_C23_LTO_MAGIC,f)==sizeof AIR_C23_LTO_MAGIC;
  for(size_t j=0;ok&&j<m->nrefs&&selected<AIR_C23_LTO_RECIPES;++j){
    Def key={.name=m->refs[j]};
    const Def *d=x->ndefs?bsearch(&key,x->defs,x->ndefs,sizeof(*x->defs),by_name):NULL;
    if(!d||!d->recipe||d->unit==unit)continue;
    ok=fwrite(d->record,1,d->bytes,f)==d->bytes;
    ++selected;
  }
  ok=ok&&fputc(0,f)!=EOF;
  if(fclose(f)||!ok)return report(x,"cannot write AIR ThinLTO import plan: %s",path);
  if(count)*count=selected;
  return 0;
}

int air_thin_plan(size_t n,const char *const *summaries,const char *const *imports,
                  unsigned *counts,char *err,size_t errcap) {
  Index x={.err=err,.errcap=err?errcap:0};
  if(x.errcap)*err='\0';
  if(!summaries||!imports||!n||n>AIR_C23_LTO_MAX_UNITS)return report(&x,"invalid AIR ThinLTO module count");
  Module m[AIR_C23_LTO_MAX_UNITS]={0};
  int result=-1;
  for(size_t i=0;i<n;++i){
    if(!summaries[i]||!imports[i]){report(&x,"missing AIR ThinLTO index path");goto done;}
    if(parse(&x,&m[i],i,summaries[i]))goto done;
  }
  if(x.ndefs>1)thin_def_sort(x.defs,x.ndefs);
  for(size_t j=1;j<x.ndefs;++j)if(!by_name(x.defs+j-1,x.defs+j)){
    Name k=x.defs[j].name;
    report(&x,"AIR ThinLTO has ambiguous participating definitions of '%.*s'",(int)k.n,(const char *)k.p);
    goto done;
  }
  for(size_t i=0;i<n;++i)if(project(&x,&m[i],i,imports[i],counts?counts+i:NULL))goto done;
  result=0;
done:
  for(size_t i=0;i<n;++i){free(m[i].buf);free(m[i].refs);}
  free(x.defs);return result;
}
