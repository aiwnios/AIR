/* DWARF32 v4 address-to-source mapping for AIR's emitted .loc rows.
 * Source-level types and objects are not present in the input; the CU is
 * intentionally minimal, so GDB can consume its statement table and ranges. */
#include "ias_dwarf.h"
/* Relative so standalone assemblair test builds (no -I include) still work. */
#include "../../include/air/sort.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* DWARF standard/extended line opcodes and CU attribute encodings. */
enum {
  L_COPY=1, L_ADV_PC=2, L_ADV_LINE=3, L_FILE=4, L_COLUMN=5,
  L_END_SEQ=1, L_SET_ADDRESS=2,
  TAG_COMPILE_UNIT=0x11, TAG_SUBPROGRAM=0x2e,
  AT_NAME=3, AT_STMT_LIST=0x10, AT_LOW_PC=0x11, AT_HIGH_PC=0x12,
  AT_LANGUAGE=0x13, AT_PRODUCER=0x25, AT_EXTERNAL=0x3f, AT_RANGES=0x55,
  FORM_ADDR=1, FORM_DATA2=5, FORM_DATA8=7, FORM_STRING=8,
  FORM_FLAG=0x0c, FORM_SEC_OFFSET=0x17
};
enum { L_BASE=-5, L_RANGE=14, L_OPBASE=13 };
const char *const ias_dwarf_names[IAS_DWARF_NPARTS]={
  ".debug_line",".debug_info",".debug_abbrev",".debug_ranges"
};
#define DWARF32_MAX UINT32_C(0xffffffef)

typedef struct {
  struct IasDwarfTable *out;
  size_t cap[IAS_DWARF_NPARTS], rcap;
  int failed;
} Builder;
typedef struct { uint64_t size; uint32_t id; size_t head, tail; } CodeSection;

static int grow(void **p,size_t *cap,size_t count,size_t item){
  if(count<=*cap)return 1;
  if(count>SIZE_MAX/item)return 0;
  size_t next=*cap<64?64:*cap;
  while(next<count){
    if(next>SIZE_MAX/item/2){next=count;break;}
    next*=2;
  }
  if(next>SIZE_MAX/item)next=count;
  void *q=realloc(*p,next*item);
  if(!q)return 0;
  *p=q;*cap=next;return 1;
}
static void bytes(Builder *b,unsigned part,const void *data,size_t size){
  if(b->failed)return;
  struct IasDwarfBlob *blob=&b->out->parts[part];
  void *p=blob->data;
  if(size>DWARF32_MAX-blob->size||
      !grow(&p,&b->cap[part],blob->size+size,1)){b->failed=1;return;}
  blob->data=p;
  memcpy(blob->data+blob->size,data,size);blob->size+=size;
}
static void fixed(Builder *b,unsigned part,uint64_t value,unsigned n){
  unsigned char buf[8];
  for(unsigned i=0;i<n;++i){buf[i]=(unsigned char)value;value>>=8;}
  bytes(b,part,buf,n);
}
static void patch32(Builder *b,unsigned part,size_t site,uint32_t value){
  if(b->failed)return;
  unsigned char *p=b->out->parts[part].data+site;
  for(unsigned i=0;i<4;++i){p[i]=(unsigned char)value;value>>=8;}
}
static void uleb(Builder *b,unsigned part,uint64_t value){
  unsigned char buf[10];unsigned n=0;
  do{
    unsigned v=(unsigned)value&127;value>>=7;
    buf[n++]=v|(value?128:0);
  }while(value);
  bytes(b,part,buf,n);
}
static void sleb(Builder *b,unsigned part,int64_t value){
  unsigned char buf[10];unsigned n=0;
  for(;;){
    unsigned v=(unsigned)value&127;
    /* Use floor division rather than a signed right shift. */
    value=value/128-(value<0&&v!=0);
    int more=!((value==0&&!(v&64))||(value==-1&&(v&64)));
    buf[n++]=v|(more?128:0);
    if(!more)break;
  }
  bytes(b,part,buf,n);
}
static void string(Builder *b,unsigned part,const char *s){bytes(b,part,s,strlen(s)+1);}
static void fix(Builder *b,unsigned from,unsigned target,int debug,unsigned width,uint64_t addend){
  if(b->failed)return;
  size_t n=b->out->nrelocs;
  void *p=b->out->relocs;
  if(n==SIZE_MAX||!grow(&p,&b->rcap,n+1,sizeof(struct IasDwarfReloc))){b->failed=1;return;}
  b->out->relocs=p;
  b->out->relocs[n]=(struct IasDwarfReloc){from,target,(unsigned)debug,width,b->out->parts[from].size,addend};
  b->out->nrelocs=n+1;
  fixed(b,from,0,width);
}
/* Duplicate section ids are rejected right after the sort. */
static inline int section_less(CodeSection a,CodeSection b){return a.id<b.id;}
AIR_DEFINE_SORT(dwarf_section_sort,CodeSection,section_less)
static CodeSection *section_find(CodeSection *p,size_t n,uint32_t id){
  while(n){
    size_t i=n/2;
    if(id==p[i].id)return p+i;
    if(id<p[i].id)n=i;
    else {p+=i+1;n-=i+1;}
  }
  return NULL;
}
static void line_header(Builder *b,const char *const *paths,size_t nf){
  unsigned part=IAS_DWARF_LINE;
  static const unsigned char basic[]={1,1,1,(unsigned char)L_BASE,L_RANGE,L_OPBASE,
    0,1,1,1,1,0,0,0,1,0,0,1};
  fixed(b,part,0,4);fixed(b,part,4,2);fixed(b,part,0,4);
  bytes(b,part,basic,sizeof basic);fixed(b,part,0,1); /* Empty directory table. */
  for(size_t i=0;i<nf;++i){
    string(b,part,paths[i]);
    fixed(b,part,0,3); /* Directory 0, no mtime or size. */
  }
  fixed(b,part,0,1);
  patch32(b,part,6,(uint32_t)(b->out->parts[part].size-10));
}
static void line_row(Builder *b,uint64_t pc_delta,int64_t line_delta){
  unsigned part=IAS_DWARF_LINE;
  /* Prefer a special opcode when both deltas fit. Check the bound before
   * multiplying an arbitrary section offset by the line range. */
  if(line_delta>=L_BASE && line_delta<L_BASE+L_RANGE &&
     pc_delta<=(uint64_t)(255-L_OPBASE-(line_delta-L_BASE))/L_RANGE){
    fixed(b,part,L_OPBASE+pc_delta*L_RANGE+(uint64_t)(line_delta-L_BASE),1);
    return;
  }
  if(pc_delta){fixed(b,part,L_ADV_PC,1);uleb(b,part,pc_delta);}
  if(line_delta){fixed(b,part,L_ADV_LINE,1);sleb(b,part,line_delta);}
  fixed(b,part,L_COPY,1);
}
static void line_program(Builder *b,const struct IasDwarfLine *rows,
                         const CodeSection *sec,const size_t *next){
  unsigned part=IAS_DWARF_LINE;
  uint64_t pc=rows[sec->head].address;
  int64_t line=1;
  uint32_t file=1,column=0;
  fixed(b,part,0,1);uleb(b,part,9);fixed(b,part,L_SET_ADDRESS,1);
  fix(b,part,sec->id,0,8,pc);
  for(size_t i=sec->head;i!=SIZE_MAX;i=next[i]){
    const struct IasDwarfLine *r=rows+i;
    if(r->file!=file){fixed(b,part,L_FILE,1);uleb(b,part,r->file);file=r->file;}
    if(r->column!=column){fixed(b,part,L_COLUMN,1);uleb(b,part,r->column);column=r->column;}
    line_row(b,r->address-pc,(int64_t)r->line-line);
    pc=r->address;line=r->line;
  }
  if(sec->size>pc){
    fixed(b,part,L_ADV_PC,1);uleb(b,part,sec->size-pc);
  }
  fixed(b,part,0,1);uleb(b,part,1);fixed(b,part,L_END_SEQ,1);
}
static void compilation_unit(Builder *b,const char *path,
                             const struct IasDwarfFunc *funcs,size_t nfuncs,
                             CodeSection *code,size_t ns){
  size_t emitted=0;
  for(size_t i=0;i<nfuncs;++i){
    const struct IasDwarfFunc *fn=funcs+i;
    if(!fn->name||!*fn->name||!fn->size)continue;
    CodeSection *s=section_find(code,ns,fn->section);
    if(!s||fn->address>s->size||fn->size>s->size-fn->address)continue;
    emitted++;
  }
  static const unsigned char abbrev_leaf[]={
    1,TAG_COMPILE_UNIT,0,
    AT_NAME,FORM_STRING,AT_PRODUCER,FORM_STRING,AT_LANGUAGE,FORM_DATA2,
    AT_STMT_LIST,FORM_SEC_OFFSET,AT_LOW_PC,FORM_ADDR,AT_RANGES,FORM_SEC_OFFSET,
    0,0,0
  };
  static const unsigned char abbrev_with_subs[]={
    1,TAG_COMPILE_UNIT,1,
    AT_NAME,FORM_STRING,AT_PRODUCER,FORM_STRING,AT_LANGUAGE,FORM_DATA2,
    AT_STMT_LIST,FORM_SEC_OFFSET,AT_LOW_PC,FORM_ADDR,AT_RANGES,FORM_SEC_OFFSET,
    0,0,
    2,TAG_SUBPROGRAM,0,
    AT_NAME,FORM_STRING,AT_EXTERNAL,FORM_FLAG,
    AT_LOW_PC,FORM_ADDR,AT_HIGH_PC,FORM_DATA8,
    0,0,0
  };
  if(emitted)bytes(b,IAS_DWARF_ABBREV,abbrev_with_subs,sizeof abbrev_with_subs);
  else bytes(b,IAS_DWARF_ABBREV,abbrev_leaf,sizeof abbrev_leaf);
  unsigned part=IAS_DWARF_INFO;
  fixed(b,part,0,4);fixed(b,part,4,2);
  fix(b,part,IAS_DWARF_ABBREV,1,4,0);fixed(b,part,8,1);
  uleb(b,part,1);
  string(b,part,path);string(b,part,"AIRcc integrated assembler");
  fixed(b,part,2,2); /* DW_LANG_C. */
  fix(b,part,IAS_DWARF_LINE,1,4,0);
  fixed(b,part,0,8); /* Base zero, so .debug_ranges holds absolute addresses. */
  fix(b,part,IAS_DWARF_RANGES,1,4,0);
  if(emitted){
    for(size_t i=0;i<nfuncs;++i){
      const struct IasDwarfFunc *fn=funcs+i;
      if(!fn->name||!*fn->name||!fn->size)continue;
      CodeSection *s=section_find(code,ns,fn->section);
      if(!s||fn->address>s->size||fn->size>s->size-fn->address)continue;
      uleb(b,part,2);
      string(b,part,fn->name);
      fixed(b,part,fn->external?1u:0u,1);
      fix(b,part,fn->section,0,8,fn->address);
      fixed(b,part,fn->size,8);
    }
    fixed(b,part,0,1); /* Terminate DW_TAG_compile_unit children. */
  }
  patch32(b,part,0,(uint32_t)(b->out->parts[part].size-4));
}
void ias_dwarf_dispose(struct IasDwarfTable *out){
  if(!out)return;
  for(unsigned i=0;i<IAS_DWARF_NPARTS;++i)free(out->parts[i].data);
  free(out->relocs);memset(out,0,sizeof *out);
}
int ias_dwarf_lines_with_funcs(const struct IasDwarfFile *files,size_t nf,
                               const struct IasDwarfLine *rows,size_t nr,
                               const struct IasDwarfSection *sections,size_t ns,
                               const struct IasDwarfFunc *funcs,size_t nfuncs,
                               struct IasDwarfTable *out,char *error,size_t cap){
  const char *why="invalid DWARF arguments",**paths=NULL;
  CodeSection *code=NULL;
  size_t *next=NULL;
  if(!out)goto fail;
  memset(out,0,sizeof *out);
  if(!nr)return 0;
  if(!files||!nf||nf>UINT32_MAX||!rows||!sections||!ns||(nfuncs&&!funcs)||
     nf>SIZE_MAX/sizeof *paths||ns>SIZE_MAX/sizeof *code||nr>SIZE_MAX/sizeof *next)goto fail;
  why="out of memory building DWARF line metadata";
  paths=calloc(nf,sizeof *paths);code=malloc(ns*sizeof *code);next=malloc(nr*sizeof *next);
  if(!paths||!code||!next)goto fail;
  why="invalid, duplicate or missing DWARF file number";
  for(size_t i=0;i<nf;++i){
    uint32_t n=files[i].number;
    if(!n||n>nf||paths[n-1]||!files[i].path||!*files[i].path)goto fail;
    paths[n-1]=files[i].path;
  }
  for(size_t i=0;i<ns;++i)
    code[i]=(CodeSection){sections[i].size,sections[i].section,SIZE_MAX,SIZE_MAX};
  dwarf_section_sort(code,ns);
  for(size_t i=1;i<ns;++i)if(code[i-1].id==code[i].id){
    why="duplicate DWARF input section";goto fail;
  }
  why="DWARF line row is out of bounds or out of order";
  for(size_t i=0;i<nr;++i){
    const struct IasDwarfLine *r=rows+i;
    CodeSection *s=section_find(code,ns,r->section);
    if(!r->file||r->file>nf||!s||r->address>s->size||s->size>INT64_MAX)goto fail;
    if(s->tail!=SIZE_MAX){
      if(r->address<rows[s->tail].address)goto fail;
      next[s->tail]=i;
    }else s->head=i;
    s->tail=i;next[i]=SIZE_MAX;
  }
  Builder b={.out=out};
  line_header(&b,paths,nf);
  for(size_t i=0;i<ns;++i)if(code[i].head!=SIZE_MAX){
    line_program(&b,rows,code+i,next);
    uint64_t start=rows[code[i].head].address;
    if(start<code[i].size){
      fix(&b,IAS_DWARF_RANGES,code[i].id,0,8,start);
      fix(&b,IAS_DWARF_RANGES,code[i].id,0,8,code[i].size);
    }
  }
  fixed(&b,IAS_DWARF_RANGES,0,8);fixed(&b,IAS_DWARF_RANGES,0,8);
  patch32(&b,IAS_DWARF_LINE,0,(uint32_t)(out->parts[IAS_DWARF_LINE].size-4));
  compilation_unit(&b,paths[0],funcs,nfuncs,code,ns);
  why="DWARF allocation or DWARF32 size limit exceeded";
  if(b.failed)goto fail;
  free(paths);free(code);free(next);return 0;
fail:
  free(paths);free(code);free(next);ias_dwarf_dispose(out);
  if(error&&cap)snprintf(error,cap,"%s",why);
  return -1;
}
int ias_dwarf_lines(const struct IasDwarfFile *files,size_t nf,
                    const struct IasDwarfLine *rows,size_t nr,
                    const struct IasDwarfSection *sections,size_t ns,
                    struct IasDwarfTable *out,char *error,size_t cap){
  return ias_dwarf_lines_with_funcs(files,nf,rows,nr,sections,ns,NULL,0,out,error,cap);
}
