/* Final placement proof: assemble only the authored assembly and AIR's
   own native bytes, then compare the actual span offsets in ELF. */
#include "../../tools/assemblair/ias.h"
#include <elf.h>

typedef struct {
  const PlacementMark *mark;
  uint64_t begin,end;
  unsigned begin_section,end_section;
} PlacementEvidence;
static bool proof_extent(size_t off,size_t len,size_t total){
  return off<=total&&len<=total-off;
}
static Elf64_Shdr proof_section(const unsigned char *data,const Elf64_Ehdr *h,unsigned i){
  Elf64_Shdr sh;memcpy(&sh,data+h->e_shoff+i*sizeof(sh),sizeof(sh));return sh;
}
static void verify_placement_stream(const char *text,size_t n,const PlacementMark *marks){
  SrcLoc at=marks->loc;
  size_t total;unsigned char *data;
  FILE *input=fmemopen((void *)text,n,"rb");
  if(!input)fe_error(at,"cannot stage final inline asm verification");
  char *obj_text=NULL;size_t obj_len=0;
  FILE *out=open_memstream(&obj_text,&obj_len);
  if(!out){fclose(input);fe_error(at,"cannot stage internal inline asm placement proof");}
  char reason[512]={0};
  int status=air_ias_assemble(input,out,at.path?at.path:"<inline assembly>",
                              AIR_IAS_KEEP_LOCALS,reason,sizeof reason);
  int flush=fclose(out);
  fclose(input);
  if(status||flush){free(obj_text);fe_error(at,"internal assembler rejected finalized inline asm placement%s%s",*reason?": ":"",reason);}
  if(obj_len<sizeof(Elf64_Ehdr)||obj_len>128*1024*1024){
    free(obj_text);fe_error(at,"invalid inline asm verification object size");
  }
  total=obj_len;data=fe_alloc(total);
  memcpy(data,obj_text,total);
  free(obj_text);
  Elf64_Ehdr h;memcpy(&h,data,sizeof(h));
  if(memcmp(h.e_ident,ELFMAG,SELFMAG)||h.e_ident[EI_CLASS]!=ELFCLASS64||
     h.e_ident[EI_DATA]!=ELFDATA2LSB||h.e_type!=ET_REL||h.e_machine!=EM_X86_64||
     h.e_shentsize!=sizeof(Elf64_Shdr)||
     !proof_extent(h.e_shoff,(size_t)h.e_shnum*sizeof(Elf64_Shdr),total))
    fe_error(at,"invalid inline asm verification ELF");
  size_t count=0;for(const PlacementMark *p=marks;p;p=p->next)count++;
  PlacementEvidence *proof=fe_alloc(count*sizeof(*proof));
  size_t i=0;for(const PlacementMark *p=marks;p;p=p->next)proof[i++]=(PlacementEvidence){.mark=p};
  static const char prefix[]=".Lair_c23_asm_span_";
  unsigned found_tables=0;
  for(unsigned k=0;k<h.e_shnum;k++){
    Elf64_Shdr sh=proof_section(data,&h,k);
    if(sh.sh_type!=SHT_SYMTAB)continue;
    if(found_tables++||sh.sh_entsize!=sizeof(Elf64_Sym)||sh.sh_link>=h.e_shnum||
       sh.sh_size%sizeof(Elf64_Sym)||!proof_extent(sh.sh_offset,sh.sh_size,total))
      fe_error(at,"invalid inline asm verification symbol table");
    Elf64_Shdr strings=proof_section(data,&h,sh.sh_link);
    if(strings.sh_type!=SHT_STRTAB||!proof_extent(strings.sh_offset,strings.sh_size,total))
      fe_error(at,"invalid inline asm verification symbol strings");
    for(size_t off=0;off<sh.sh_size;off+=sizeof(Elf64_Sym)){
      Elf64_Sym sym;memcpy(&sym,data+sh.sh_offset+off,sizeof(sym));
      if(sym.st_name>=strings.sh_size)fe_error(at,"invalid inline asm verification symbol");
      const char *name=(const char*)data+strings.sh_offset+sym.st_name;
      if(!memchr(name,0,strings.sh_size-sym.st_name))fe_error(at,"unterminated verification symbol");
      static const char anchor_prefix[]=".Lair_c23_asm_scope_";
      if(!strncmp(name,anchor_prefix,sizeof(anchor_prefix)-1)){
        if(!sym.st_shndx||sym.st_shndx>=h.e_shnum||
           ELF64_ST_BIND(sym.st_info)!=STB_LOCAL||
           sym.st_value>proof_section(data,&h,sym.st_shndx).sh_size)
          fe_error(at,"unresolved inline asm placement anchor");
      }
      if(strncmp(name,prefix,sizeof(prefix)-1))continue;
      const char *p=name+sizeof(prefix)-1,*end=p+strlen(p);
      unsigned serial;
      if(!place_uint(&p,end,&serial)||end-p!=2||p[0]!='_'||(p[1]!='b'&&p[1]!='e'))
        fe_error(at,"invalid inline asm placement marker");
      for(size_t j=0;j<count;j++)if(proof[j].mark->serial==serial){
        PlacementEvidence *e=&proof[j];
        unsigned *section=p[1]=='b'?&e->begin_section:&e->end_section;
        uint64_t *value=p[1]=='b'?&e->begin:&e->end;
        if(*section||!sym.st_shndx||sym.st_shndx>=h.e_shnum||ELF64_ST_BIND(sym.st_info)!=STB_LOCAL)
          fe_error(e->mark->loc,"invalid inline asm placement marker address");
        *section=sym.st_shndx;*value=sym.st_value;break;
      }
    }
  }
  for(i=0;i<count;i++){
    const PlacementEvidence *e=&proof[i];
    if(!e->begin_section||e->begin_section!=e->end_section||e->end<e->begin||
       e->end-e->begin!=e->mark->len)
      fe_error(e->mark->loc,"final inline assembler changed its measured instruction span");
    Elf64_Shdr sh=proof_section(data,&h,e->begin_section);
    if(sh.sh_type!=SHT_PROGBITS||!(sh.sh_flags&SHF_EXECINSTR)||e->end>sh.sh_size)
      fe_error(e->mark->loc,"final inline assembler escaped its code section");
    unsigned alignment=e->mark->alignment;
    if(alignment>1&&(sh.sh_addralign<alignment||(sh.sh_addralign&(alignment-1))||
        (e->begin&(alignment-1))!=e->mark->phase))
      fe_error(e->mark->loc,"final inline assembler starts at a different alignment phase");
  }
}
