#include "cir.h"
#include "cir_object_stream.h"
#include <inttypes.h>
#include <string.h>

static void symbol(FILE *out, const char *s) {
  fputc('"', out);
  for (const unsigned char *p=(const unsigned char *)s; *p; ++p) {
    if (*p=='"' || *p=='\\') fputc('\\',out);
    if (*p<32 || *p==127) fe_error((SrcLoc){0}, "CIR: control character in an ELF symbol");
    fputc(*p,out);
  }
  fputc('"',out);
}

static void bytes(FILE *out, const unsigned char *data, size_t begin, size_t end, AirIasStream *stream) {
  if (begin==end) return;
  if (!data) { fprintf(out,"\t.zero %zu\n",end-begin); return; }
  if(stream){cir_object_bytes(out,stream,data+begin,end-begin);return;}
  for (size_t i=begin;i<end;++i) {
    if ((i-begin)%16==0) fputs("\t.byte ",out);
    else fputc(',',out);
    fprintf(out,"0x%02x",(unsigned)data[i]);
    if ((i-begin)%16==15 || i+1==end) fputc('\n',out);
  }
}

static bool named_section(const char *s,const char *prefix) {
  size_t n=strlen(prefix);return !strncmp(s,prefix,n)&&(s[n]==0||s[n]=='.');
}
bool cir_retains_section(const CirModule *m,const char *section){
  for(size_t j=0;j<m->len;j++)if(m->fns[j]->retain&&m->fns[j]->section&&
        !strcmp(m->fns[j]->section,section))return true;
  for(size_t j=0;j<m->ndata;j++)if(m->data[j].retain&&m->data[j].section&&
        !strcmp(m->data[j].section,section))return true;
  return false;
}
static bool specific_section(FILE *out,const CirData *d,const char *s,bool retain,bool dynamic_reloc) {
  const char *elf="progbits";
  bool nobits=named_section(s,".bss")||named_section(s,".sbss")||named_section(s,".tbss");
  bool startup=named_section(s,".init_array")||named_section(s,".preinit_array")||named_section(s,".fini_array");
  if(nobits){
    elf="nobits";
    if(d->nrelocs)fe_error((SrcLoc){0},"NOBITS section '%s' cannot contain relocations",s);
    for(size_t j=0;d->bytes&&j<d->size;j++)if(d->bytes[j])
      fe_error((SrcLoc){0},"NOBITS section '%s' cannot contain a nonzero initializer",s);
  }else if(startup){
    elf=named_section(s,".init_array")?"init_array":named_section(s,".fini_array")?"fini_array":"preinit_array";
  }else if(named_section(s,".note"))elf="note";
  const char *flags=d->tls?"awT":!nobits&&!startup&&d->readonly&&!dynamic_reloc?"a":"aw";
  fputs("\t.section ",out);symbol(out,s);fprintf(out,",\"%s%s\",@%s\n",flags,retain?"R":"",elf);
  return nobits;
}
void cir_emit_symbol_visibility(FILE *out,const CirModule *m,const char *name) {
  const CirVisibility *v=cir_symbol_visibility(m,name);
  if(!v||v->visibility==FE_VIS_DEFAULT)return;
  const char *directive=v->visibility==FE_VIS_HIDDEN?"\t.hidden ":
    v->visibility==FE_VIS_INTERNAL?"\t.internal ":"\t.protected ";
  fputs(directive,out);symbol(out,name);fputc('\n',out);
}
void cir_emit_links(FILE *out,const CirModule *m) {
  for(size_t j=0;j<m->nlinks;j++){
    const CirLink *l=&m->links[j];
    fputs(l->weak?"\t.weak ":l->internal?"\t.local ":"\t.globl ",out);
    symbol(out,l->name);fputc('\n',out);
    cir_emit_symbol_visibility(out,m,l->name);
    if(l->target){
      cir_emit_symbol_visibility(out,m,l->target);
      /* Let the assembler copy the finished symbol's type, value, section
         and size. Binding belongs to the alias, never to the target. */
      fputs("\t.set ",out);symbol(out,l->name);fputs(", ",out);
      symbol(out,l->target);fputc('\n',out);
    }
  }
}
void cir_emit_data_stream(FILE *out, const CirModule *m, CirCodeModel model, bool data_sections,
                   unsigned min_align, AirIasStream *stream) {
  if (m->file_asm.len) {
    fputs("\t.text\n",out);
    for(size_t j=0;j<m->file_asm.len;j++)fprintf(out,"#APP\n%s\n#NO_APP\n",m->file_asm.data[j]);
    fputs("\t.text\n\t.code64\n\t.att_syntax prefix\n",out);
  }
  for (size_t j=0;j<m->ndata;++j) {
    const CirData *d=&m->data[j];
    bool zero=!d->bytes && !d->nrelocs;
    bool nobits=false;
    bool dynamic_reloc=model==CIR_PIC&&d->nrelocs;
    if(d->section){
      /* A named section has one ELF flag set. In position-independent code,
         one pointer initializer makes all its otherwise-readonly data writable
         for dynamic relocations. Static relocations need no run-time writes. */
      if(model==CIR_PIC&&d->readonly&&!dynamic_reloc)
        for(size_t k=0;k<m->ndata;k++)
          if(m->data[k].readonly&&m->data[k].nrelocs&&m->data[k].section&&
             !strcmp(m->data[k].section,d->section)){dynamic_reloc=true;break;}
      nobits=specific_section(out,d,d->section,cir_retains_section(m,d->section),dynamic_reloc);
    }
    else if(d->retain||data_sections){
      const char *prefix=d->tls?(zero?".tbss.":".tdata."):
        d->readonly&&data_sections?(dynamic_reloc?".data.rel.ro.":".rodata."):
        zero?".bss.":d->readonly&&!dynamic_reloc?".rodata.":".data.";
      size_t len=strlen(prefix)+strlen(d->name)+1;
      char *sec=fe_alloc(len);snprintf(sec,len,"%s%s",prefix,d->name);
      nobits=specific_section(out,d,sec,d->retain,dynamic_reloc);
    }
    else if (d->tls) fputs(zero?"\t.section .tbss,\"awT\",@nobits\n":"\t.section .tdata,\"awT\",@progbits\n",out);
    else if (zero) fputs("\t.bss\n",out);
    else if (d->readonly && !dynamic_reloc) fputs("\t.section .rodata\n",out);
    else if (d->readonly) fputs("\t.section .data.rel.ro,\"aw\",@progbits\n",out);
    else fputs("\t.data\n",out);
    if (!d->internal) { fputs(d->weak?"\t.weak ":"\t.globl ",out); symbol(out,d->name); fputc('\n',out); }
    cir_emit_symbol_visibility(out,m,d->name);
    fputs("\t.type ",out); symbol(out,d->name); fputs(d->tls?", @tls_object\n":", @object\n",out);
    /* Some targets cannot form every symbol address: s390x larl encodes only
       even targets, so every addressable object starts on a 2-byte boundary. */
    size_t align = d->align < min_align ? min_align : d->align;
    fprintf(out,"\t.balign %zu\n", align);
    symbol(out,d->name); fputs(":\n",out);
    size_t cursor=0;
    for (size_t k=0;k<d->nrelocs;++k) {
      const CirReloc *r=&d->relocs[k];
      const char *directive=r->width==1?".byte":r->width==2?".short":r->width==4?".long":".quad";
      if (r->offset<cursor) fe_error((SrcLoc){0},"CIR: unordered or overlapping relocation in %s",d->name);
      bytes(out,d->bytes,cursor,r->offset,stream);
      cir_emit_symbol_visibility(out,m,r->symbol);
      if(r->subtract)cir_emit_symbol_visibility(out,m,r->subtract);
      fprintf(out,"\t%s ",directive); symbol(out,r->symbol);
      if (r->subtract) { fputc('-',out); symbol(out,r->subtract); }
      if (r->addend) fprintf(out,"%+" PRId64,r->addend);
      fputc('\n',out);
      cursor=r->offset+r->width;
    }
    bytes(out,nobits?NULL:d->bytes,cursor,d->size,stream);
    fputs("\t.size ",out); symbol(out,d->name); fprintf(out,", %zu\n",d->size);
    if(j<m->asan_global_count&&m->asan_global_tail[j])
      fprintf(out,"\t.zero %zu\n",m->asan_global_tail[j]);
  }
}

void cir_emit_data(FILE *out,const CirModule *m,CirCodeModel model,bool data_sections,unsigned min_align){
  cir_emit_data_stream(out,m,model,data_sections,min_align,NULL);
}
