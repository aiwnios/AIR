/* Verify the in/out relocations and the complete executable extent of a
   whitelisted auxiliary excursion; unrelated side metadata stays separate. */
static bool measure_marker_name(const char *name,const char *prefix,unsigned *ordinal){
  size_t len=strlen(prefix);
  if(strncmp(name,prefix,len))return false;
  name+=len;return aux_number(&name,ordinal)&&!*name;
}
static void capture_aux_symbol(SrcLoc l,Text *t,const char *name,Elf64_Sym s,
                               unsigned code_section){
  if(!t->aux.present||t->aux.ambiguous||!t->njumps)return;
  unsigned i;
  if(measure_marker_name(name,local_jump_marker,&i)){
    if(i>=t->njumps||s.st_shndx!=code_section||ELF64_ST_BIND(s.st_info)!=STB_LOCAL||
       t->jumps[i].address!=UINT64_MAX)fe_error(l,"invalid inline assembler local jump marker");
    t->jumps[i].address=s.st_value;
    return;
  }
  if(measure_marker_name(name,aux_marker,&i)){
    if(i>=4||t->aux.spelling[i]==SIZE_MAX||t->aux.address[i]!=UINT64_MAX||
       ELF64_ST_BIND(s.st_info)!=STB_LOCAL||!s.st_shndx||s.st_shndx==code_section||
       (t->aux.section&&s.st_shndx!=t->aux.section))
      fe_error(l,"invalid inline assembler auxiliary block marker");
    t->aux.section=s.st_shndx;t->aux.address[i]=s.st_value;
    return;
  }
  char prefix[64];
  int n=snprintf(prefix,sizeof prefix,".Lair_c23_asm_goto_%u_",t->site_id);
  if(n<0||(size_t)n>=sizeof prefix)fe_error(l,"invalid inline assembler successor prefix");
  if(measure_marker_name(name,prefix,&i)){
    if(!i||i>t->goto_count||s.st_shndx!=code_section||ELF64_ST_BIND(s.st_info)!=STB_LOCAL||
       t->successors[i-1]!=UINT64_MAX)fe_error(l,"invalid inline assembler successor symbol");
    t->successors[i-1]=s.st_value;
  }
}
static Elf64_Shdr measured_section(const unsigned char *buf,const Elf64_Ehdr *h,unsigned n){
  Elf64_Shdr sh;memcpy(&sh,buf+h->e_shoff+n*sizeof(sh),sizeof(sh));return sh;
}
static bool section_pc32_target(const Elf64_Sym *s,const Elf64_Rela *r,
                                unsigned section,uint64_t address){
  return ELF64_R_TYPE(r->r_info)==R_X86_64_PC32&&s->st_shndx==section&&
    ELF64_ST_TYPE(s->st_info)==STT_SECTION&&ELF64_ST_BIND(s->st_info)==STB_LOCAL&&
    !s->st_value&&r->r_addend>=-4&&r->r_addend<=INT64_MAX-4&&
    (uint64_t)(r->r_addend+4)==address;
}
static bool verify_auxiliary(SrcLoc l,Text *t,const MeasuredSymbols *m,size_t size,
                             const Elf64_Ehdr *h,unsigned code_section,size_t code_size){
  AuxSite *a=&t->aux;
  if(a->validated)return true;
  if(!a->section||a->section>=h->e_shnum||a->section==code_section)return false;
  Elf64_Shdr dst=measured_section(m->bytes,h,a->section);
  if(dst.sh_type!=SHT_PROGBITS||(dst.sh_flags&(SHF_ALLOC|SHF_WRITE|SHF_EXECINSTR))!=(SHF_ALLOC|SHF_EXECINSTR)||
     !extent(dst.sh_offset,dst.sh_size,size))return false;
  uint64_t entry=a->address[AUX_ENTRY],jmp=a->address[AUX_JMP],end=a->address[AUX_END];
  if(entry>=end||end>dst.sh_size||jmp>=end||end-jmp!=5)return false;
  const unsigned char *code=m->bytes+dst.sh_offset;
  if(code[jmp]!=0xe9||memcmp(code+jmp+1,"\0\0\0\0",4)||
     t->successors[a->no-1]>=code_size)return false;
  enum {TEST_RELOC=1,COND_RELOC=2,JMP_RELOC=4};
  unsigned need=JMP_RELOC,seen=0;
  uint64_t cond=a->address[AUX_COND];
  if(a->test_operand){
    /* TEST r/m8, imm8 with a pure RIP-relative ModRM and no prefixes. */
    if(cond<=entry||cond-entry!=7||cond>=jmp||jmp-cond!=6||
       code[entry]!=0xf6||code[entry+1]!=0x05||
       memcmp(code+entry+2,"\0\0\0\0",4)||code[cond]!=0x0f||
       code[cond+1]!=a->condition||memcmp(code+cond+2,"\0\0\0\0",4)||
       t->successors[a->yes-1]>=code_size)return false;
    need|=TEST_RELOC|COND_RELOC;
  }else if(entry!=jmp)return false;
  for(unsigned j=0;j<h->e_shnum;j++){
    Elf64_Shdr rel=measured_section(m->bytes,h,j);
    if(rel.sh_info!=a->section||(rel.sh_type!=SHT_REL&&rel.sh_type!=SHT_RELA))continue;
    if(rel.sh_type!=SHT_RELA||rel.sh_entsize!=sizeof(Elf64_Rela)||
       rel.sh_size%sizeof(Elf64_Rela)||!extent(rel.sh_offset,rel.sh_size,size)||
       rel.sh_link>=h->e_shnum||
       measured_section(m->bytes,h,rel.sh_link).sh_offset!=m->table.sh_offset)return false;
    for(size_t k=0;k<rel.sh_size;k+=sizeof(Elf64_Rela)){
      Elf64_Rela r;memcpy(&r,m->bytes+rel.sh_offset+k,sizeof r);
      if(r.r_offset<entry||r.r_offset>=end)continue;
      Elf64_Sym target;const char *name=measured_symbol(l,m,ELF64_R_SYM(r.r_info),&target);
      unsigned bit=0;
      if(r.r_offset==jmp+1&&section_pc32_target(&target,&r,code_section,t->successors[a->no-1]))
        bit=JMP_RELOC;
      else if(a->test_operand&&r.r_offset==cond+2&&
              section_pc32_target(&target,&r,code_section,t->successors[a->yes-1]))
        bit=COND_RELOC;
      else if(a->test_operand&&r.r_offset==entry+2&&ELF64_R_TYPE(r.r_info)==R_X86_64_PC32&&
              !strcmp(name,a->test_operand->symbol)&&
              (uint64_t)a->test_operand->addend-(uint64_t)r.r_addend==5)
        bit=TEST_RELOC;
      if(!bit||(seen&bit))return false;
      seen|=bit;
    }
  }
  a->validated=seen==need;
  return a->validated;
}
static bool permitted_local_jump(SrcLoc l,Text *t,const MeasuredSymbols *m,size_t size,
                                  const Elf64_Ehdr *h,unsigned code_section,
                                  const unsigned char *code,size_t length,Elf64_Rela r){
  if(!t->aux.present||t->aux.ambiguous||!t->njumps||ELF64_R_TYPE(r.r_info)!=R_X86_64_PC32||
     r.r_offset<1||!extent(r.r_offset,4,length)||code[r.r_offset-1]!=0xe9||
     memcmp(code+r.r_offset,"\0\0\0\0",4))return false;
  for(size_t i=0;i<t->njumps;i++){
    LocalJump *j=&t->jumps[i];
    if(j->relocated||j->address!=r.r_offset-1||j->label!=t->aux.label||
       j->forward!=(j->offset<t->aux.spelling[AUX_ENTRY]))continue;
    Elf64_Sym dest;(void)measured_symbol(l,m,ELF64_R_SYM(r.r_info),&dest);
    if(!section_pc32_target(&dest,&r,t->aux.section,t->aux.address[AUX_ENTRY])||
       !verify_auxiliary(l,t,m,size,h,code_section,length))
      fe_error(l,"invalid relocation or control edge in inline asm auxiliary block");
    j->relocated=true;return true;
  }
  return false;
}
