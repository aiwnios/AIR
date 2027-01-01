/* Explicit, local preprocessing prefix. This is not a serialized parser AST.
 * A prefix starts at the same boundary as one -include; complete emitted
 * tokens and active #define/#undef operations survive. No containing TU,
 * pointer, live hash bucket or compiled machine code is serialized.
 *
 * The source and search witnesses deliberately favor exact validation over
 * filesystem timestamp heuristics. A normal invocation never opens a PCH. */
#if defined(__linux__) && !defined(__wasi__) && !defined(AIR_C23_WASI_HOST)
enum { PCH_LIMIT=128*1024*1024, PCH_MAX_NAMES=1000000, PCH_MAX_FILES=16384 };
typedef struct { unsigned char *v; size_t n,cap; } PhBuf;
typedef struct { const char *s; uint32_t hash,id; } PhName;
typedef struct { uint32_t words[7],hash,id; } PhAtomSlot;
typedef struct { const char *ptr; uint32_t id; } PhHotName;
typedef struct { const char *path,*bytes; FileKey key; size_t len; } PhSource;
typedef struct FePchBuild {
  PhBuf dictionary,actions,atoms;
  PhAtomSlot *slots;size_t atom_n,atom_cap;
  PhHotName hot_names[512];
  PhName *names; size_t name_n,name_cap;
  PhSource *files; size_t file_n,file_cap,source_bytes;
  uint32_t action_n;
  bool printable_pragma;
} FePchBuild;
typedef struct { const unsigned char *p,*end; } PhRead;
typedef struct { const char *s,*ident; size_t n; } PhEntry;
typedef struct { PhEntry *v; uint32_t n; size_t spelling_bytes; Tok *atoms; uint32_t atom_n; } PhStrings;
static const unsigned char ph_magic[8]={'A','I','R','P','C','H',3,0};
static void ph_bad(void) { fe_error((SrcLoc){0},"invalid or truncated AIR PCH artifact"); }
static void *ph_resize(void *v,size_t n,size_t width){
  if(!width||n>PCH_LIMIT/width)fe_error((SrcLoc){0},"AIR PCH limits exceeded");
  void *q=realloc(v,n*width);if(!q)fe_error((SrcLoc){0},"out of memory");return q;
}
static void ph_bytes(PhBuf *b,const void *s,size_t n){
  if(n>PCH_LIMIT-b->n)fe_error((SrcLoc){0},"AIR PCH size limit exceeded");
  size_t need=b->n+n;
  if(need>b->cap){size_t cap=b->cap?b->cap:256;while(cap<need)cap*=2;
    b->v=ph_resize(b->v,cap,1);b->cap=cap;}
  if(n)memcpy(b->v+b->n,s,n);
  b->n=need;
}
static void ph_u32(PhBuf *b,uint32_t x){
  unsigned char v[4]={(unsigned char)x,(unsigned char)(x>>8),(unsigned char)(x>>16),(unsigned char)(x>>24)};
  ph_bytes(b,v,4);
}
static void ph_u64(PhBuf *b,uint64_t x){ph_u32(b,(uint32_t)x);ph_u32(b,(uint32_t)(x>>32));}
static void ph_string(PhBuf *b,const char *s){
  size_t len=strlen(s);if(len>=PCH_LIMIT)ph_bad();ph_u32(b,(uint32_t)len);ph_bytes(b,s,len+1);
}
static const unsigned char *ph_take(PhRead *r,size_t n){
  if(n>(size_t)(r->end-r->p))ph_bad();
  const unsigned char *v=r->p;r->p+=n;return v;
}
static uint32_t ph_word(const unsigned char *p){
  return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
static uint32_t ph_get(PhRead *r){return ph_word(ph_take(r,4));}
static uint64_t ph_get64(PhRead *r){
  uint64_t lo=ph_get(r);uint64_t hi=ph_get(r);return lo|(hi<<32);
}
static uint32_t ph_count(PhRead *r,unsigned max,unsigned minbytes){
  uint32_t n=ph_get(r);if(n>max || (minbytes&&n>(size_t)(r->end-r->p)/minbytes))ph_bad();return n;
}
static PhRead ph_section(PhRead *r){
  uint32_t n=ph_get(r);const unsigned char *s=ph_take(r,n);return (PhRead){s,s+n};
}
static uint32_t ph_name(FePchBuild *b,const char *s){
  if(!s)return 0;
  if((b->name_n+1)*2>b->name_cap){
    size_t cap=b->name_cap?b->name_cap*2:1024;
    PhName *slots=calloc(cap,sizeof *slots);if(!slots)fe_error((SrcLoc){0},"out of memory");
    for(size_t i=0;i<b->name_cap;i++)if(b->names[i].s){
      size_t k=b->names[i].hash&(cap-1);while(slots[k].s)k=(k+1)&(cap-1);slots[k]=b->names[i];}
    free(b->names);b->names=slots;b->name_cap=cap;
  }
  uint32_t h=fe_name_hash(s);size_t k=h&(b->name_cap-1);
  while(b->names[k].s){
    if(b->names[k].hash==h&&!strcmp(b->names[k].s,s))return b->names[k].id;
    k=(k+1)&(b->name_cap-1);
  }
  if(b->name_n>=PCH_MAX_NAMES)ph_bad();
  /* Some names originate in temporary strings during recording. */
  b->names[k]=(PhName){fe_copy(s,strlen(s)),h,(uint32_t)++b->name_n};
  ph_string(&b->dictionary,s);return b->names[k].id;
}
static PhEntry *ph_entry(PhRead *r,PhStrings *d){
  uint32_t i=ph_get(r);if(!i||i>d->n)ph_bad();return &d->v[i];
}
static const char *ph_text(PhRead *r,PhStrings *d){return ph_entry(r,d)->s;}
/* Lexer token spellings, original UCN spellings and source paths have TU
 * lifetime. Cache their stable addresses as an accelerator only; assigned
 * dictionary IDs still come from exact content equality in source order. */
static uint32_t ph_token_name(FePchBuild *b,const char *s){
  if(!s)return 0;
  uintptr_t a=(uintptr_t)s;
  PhHotName *h=&b->hot_names[((a>>3)^(a>>15))&511];
  if(h->ptr==s)return h->id;
  uint32_t id=ph_name(b,s);h->ptr=s;h->id=id;return id;
}
/* An atom is the immutable portion of a token, including *logical* (not
 * process-local table index) expansion coordinates. Real headers repeat
 * these descriptions heavily. Each use only carries atom ID, line, column.
 * This reduces both serialized size and repeated interning/validation. */
static void ph_tok(FePchBuild *b,PhBuf *v,Tok t){
  uint32_t bits=t.kind|((uint32_t)t.pack<<8)|((uint32_t)t.x64_isa<<16)|
    ((uint32_t)t.spaced<<24)|((uint32_t)t.source_start<<25)|
    ((uint32_t)t.system_header<<26)|((uint32_t)t.has_spelling<<27)|
    ((uint32_t)t.expansion_kind<<28);
  uint32_t w[7]={bits,ph_token_name(b,t.text),ph_token_name(b,t.loc.path),
    fe_token_hash(&t),t.has_spelling?ph_token_name(b,fe_spelling(t)):0,0,0};
  if(t.expansion_kind==FE_EXP_AUX){
    w[5]=fe_token_expansion_line(&t);w[6]=fe_token_expansion_column(&t);}
  uint32_t h=2166136261u;
  for(size_t i=0;i<7;i++)h=(h^w[i])*16777619u;
  if((b->atom_n+1)*2>b->atom_cap){
    size_t cap=b->atom_cap?b->atom_cap*2:1024;
    PhAtomSlot *table=calloc(cap,sizeof *table);if(!table)fe_error((SrcLoc){0},"out of memory");
    for(size_t i=0;i<b->atom_cap;i++)if(b->slots[i].id){
      size_t k=b->slots[i].hash&(cap-1);while(table[k].id)k=(k+1)&(cap-1);
      table[k]=b->slots[i];}
    free(b->slots);b->slots=table;b->atom_cap=cap;
  }
  size_t k=h&(b->atom_cap-1);
  while(b->slots[k].id && (b->slots[k].hash!=h||memcmp(b->slots[k].words,w,sizeof w)))
    k=(k+1)&(b->atom_cap-1);
  if(!b->slots[k].id){
    if(b->atom_n>=PCH_MAX_NAMES)ph_bad();
    memcpy(b->slots[k].words,w,sizeof w);b->slots[k].hash=h;
    b->slots[k].id=(uint32_t)++b->atom_n;
    for(size_t i=0;i<7;i++)ph_u32(&b->atoms,w[i]);
  }
  ph_u32(v,b->slots[k].id);ph_u32(v,t.loc.line);ph_u32(v,t.loc.column);
}
/* Literal consumers expect lexer-delimited spellings. Check the boundary
 * before passing an atom into the existing parser. Escape semantics still
 * belong to the normal language frontend, not the wire reader. */
static bool ph_quoted(const char *s,size_t n,char quote_char){
  size_t i=0;
  if(i<n&&(s[i]=='L'||s[i]=='u'||s[i]=='U')){
    if(s[i++]=='u'&&i<n&&s[i]=='8')++i;
  }
  if(i>=n||s[i++]!=quote_char)return false;
  while(i<n){
    char c=s[i++];
    if(c==quote_char)return i==n;
    if(c=='\\'){if(i==n)return false;++i;}
  }
  return false;
}
static void ph_read_atoms(PhRead *r,PhStrings *d){
  d->atom_n=ph_count(r,PCH_MAX_NAMES,28);PhRead ar=ph_section(r);
  if((uint64_t)d->atom_n*28!=(uint64_t)(ar.end-ar.p))ph_bad();
  d->atoms=calloc((size_t)d->atom_n+1,sizeof *d->atoms);
  if(!d->atoms)fe_error((SrcLoc){0},"out of memory");
  for(size_t i=1;i<=d->atom_n;i++){
    uint32_t bits=ph_get(&ar),exp=bits>>28;Tok *t=&d->atoms[i];
    t->kind=bits&255;t->pack=(bits>>8)&255;t->x64_isa=(bits>>16)&255;
    if(t->kind==T_EOF||t->kind==T_ERR||t->kind>T_OTHER||exp>FE_EXP_AUX)ph_bad();
    t->spaced=(bits>>24)&1;t->source_start=(bits>>25)&1;
    t->system_header=(bits>>26)&1;t->has_spelling=(bits>>27)&1;
    PhEntry *s=ph_entry(&ar,d);t->text=s->s;
    uint32_t path=ph_get(&ar);if(path>d->n)ph_bad();t->loc.path=path?d->v[path].s:NULL;
    t->hash=ph_get(&ar);uint32_t orig=ph_get(&ar),line=ph_get(&ar),col=ph_get(&ar);
    if(orig>d->n||t->has_spelling!=(orig!=0))ph_bad();
    if(t->kind==T_IDENT && !s->n)ph_bad();
    if((t->kind==T_STRING && !ph_quoted(s->s,s->n,'"'))||
       (t->kind==T_CHARACTER && !ph_quoted(s->s,s->n,39)))ph_bad();
    if(t->kind==T_HEADER && (s->n<2 || !((s->s[0]=='<'&&s->s[s->n-1]=='>')||
       (s->s[0]=='"'&&s->s[s->n-1]=='"'))))ph_bad();
    if(orig){
      if(t->kind!=T_IDENT)ph_bad();
      size_t size=s->n+d->v[orig].n+2;
      if(size>PCH_LIMIT-d->spelling_bytes)ph_bad();
      d->spelling_bytes+=size;
      char *text=fe_spell_alloc(size);memcpy(text,s->s,s->n+1);
      memcpy(text+s->n+1,d->v[orig].s,d->v[orig].n+1);t->text=text;
    }else if(t->kind==T_IDENT){
      if(!s->ident){uint32_t fnv;
        s->ident=fe_intern_ident(s->s,s->n,fe_ident_fast_hash(s->s,s->n),&fnv);}
      t->text=s->ident;
    }
    t->expansion_kind=exp;
    if(exp==FE_EXP_AUX)t->hash=fe_token_expansion_intern(t->hash,line,col);
    else if(line||col)ph_bad();
  }
}
static inline void ph_decode_token(Tok *dst,const Tok *atoms,const unsigned char *v,uint32_t id){
  *dst=atoms[id];
  dst->loc.line=ph_word(v+4);dst->loc.column=ph_word(v+8);
}
static void ph_read_tokens(PhRead *r,const PhStrings *d,Tok *dst,size_t n){
  if(n>(size_t)(r->end-r->p)/12)ph_bad();
  const unsigned char *v=ph_take(r,n*12);
  for(size_t i=0;i<n;i++,v+=12){
    uint32_t id=ph_word(v);if(!id||id>d->atom_n)ph_bad();
    ph_decode_token(dst+i,d->atoms,v,id);
  }
}
/* Replay retains the existing compact token triples for dormant macros.
 * The atom indices and definition-time diagnostic operators have all been
 * checked before installation; decode exactly once on native use. */
static void materialize_macro_body(PP *p,Macro *m){
  if(!m->packed_body)return;
  Tok *body=macro_alloc(p,m->body_len*sizeof *body);
  const unsigned char *v=m->packed;
  for(size_t i=0;i<m->body_len;i++,v+=12){
    ph_decode_token(body+i,p->pch_atoms,v,ph_word(v));
  }
  m->body=body;m->packed_body=false;
}
/* Returns a complete function-like parameter prefix, only if every body
 * token has a valid atom and no eager diagnostic operator. All other
 * directives go through the ordinary full-token definition path. */
static size_t ph_packed_prefix(const PhRead *r,const PhStrings *d,size_t n){
  if(n<4||n>(size_t)(r->end-r->p)/12)return 0;
  const unsigned char *v=r->p;size_t prefix=0;bool eager=false;
  for(size_t i=0;i<n;i++,v+=12){
    uint32_t id=ph_word(v);if(!id||id>d->atom_n)ph_bad();
    const Tok *t=&d->atoms[id];
    if(i==0){if(t->kind!=T_IDENT)return 0;}
    else if(i==1){if(t->spaced||!pp_punct1(t,'('))return 0;}
    else if(!prefix){if(pp_punct1(t,')'))prefix=i+1;}
    else if(macro_eager_token(t))eager=true;
  }
  return prefix&&prefix<n&&!eager?prefix:0;
}
static void pch_pragma_mode(PP *p){p->pch->printable_pragma=true;}
static void pch_macro(PP *p,const Tok *t,size_t n,bool undef){
  FePchBuild *b=p->pch;
  if(!n||n>PCH_LIMIT/sizeof(Tok)||b->action_n==PCH_MAX_NAMES)ph_bad();
  ++b->action_n;ph_u32(&b->actions,undef);ph_u32(&b->actions,(uint32_t)n);
  for(size_t i=0;i<n;i++)ph_tok(b,&b->actions,t[i]);
}
/* Target pragmas update the feature macro table and a push/pop stack.
 * Record the directive in the same log as explicit macro operations. The
 * parser-visible target token, when emitted, is already in the output span. */
static void pch_target(PP *p,Tok at,const Tok *t,size_t n){
  FePchBuild *b=p->pch;
  if(n<2||n>=PCH_LIMIT/sizeof(Tok)||b->action_n==PCH_MAX_NAMES)ph_bad();
  ++b->action_n;ph_u32(&b->actions,2);ph_u32(&b->actions,(uint32_t)(n+1));
  ph_tok(b,&b->actions,at);
  for(size_t i=0;i<n;i++)ph_tok(b,&b->actions,t[i]);
}
static void pch_source(PP *p,const char *path,FileKey key,const char *bytes){
  FePchBuild *b=p->pch;size_t len=strlen(bytes);
  if(!key.valid)fe_error((SrcLoc){path,1,1},"AIR PCH requires regular header files");
  for(size_t i=0;i<b->file_n;i++)if(!strcmp(b->files[i].path,path)){
    PhSource *f=&b->files[i];if(f->len!=len||memcmp(f->bytes,bytes,len)||!file_key_eq(f->key,key))
      fe_error((SrcLoc){path,1,1},"header changed during PCH generation");
    return;
  }
  if(b->file_n==PCH_MAX_FILES||len>PCH_LIMIT-b->source_bytes)ph_bad();
  if(b->file_n==b->file_cap){b->file_cap=b->file_cap?b->file_cap*2:16;
    b->files=ph_resize(b->files,b->file_cap,sizeof *b->files);}
  b->files[b->file_n++]=(PhSource){path,fe_copy(bytes,len),key,len};
  b->source_bytes+=len;
}
/* Restrict explicit generation to bounded regular files before reading.
 * In particular a named pipe must not hang creation. Keep the descriptor
 * returned by normal include search, and reject concurrent replacements or
 * unexpected growth instead of snapshotting two different inputs. */
static char *pch_input(PP *p,const char *path,FileKey key,int fd){
  if(fd<0)fd=open(path,O_RDONLY|O_NONBLOCK);
  struct stat st;
  if(fd<0||fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<0||
     st.st_size>PCH_LIMIT||!file_key_eq(key,file_key_from_stat(&st))){
    if(fd>=0)close(fd);
    fe_error((SrcLoc){path,1,1},"AIR PCH requires a bounded regular header file");
  }
  size_t len=(size_t)st.st_size,at=0;
  char *bytes=malloc(len+1);if(!bytes)fe_error((SrcLoc){0},"out of memory");
  while(at<len){
    ssize_t n=read(fd,bytes+at,len-at);
    if(n<0&&errno==EINTR)continue;
    if(n<=0)break;
    at+=(size_t)n;
  }
  char extra;ssize_t left;
  do{left=read(fd,&extra,1);}while(left<0&&errno==EINTR);
  if(close(fd)||at!=len||left!=0||memchr(bytes,0,len)){
    free(bytes);fe_error((SrcLoc){path,1,1},"invalid or changing source during AIR PCH generation");
  }
  bytes[len]=0;pch_source(p,path,key,bytes);return bytes;
}
static void ph_list(PhBuf *b,const Strs *s){
  ph_u32(b,(uint32_t)s->len);for(size_t i=0;i<s->len;i++)ph_string(b,s->data[i]);
}
/* Serialize option values rather than struct bytes/padding. The local
 * compiler identity also invalidates artifacts after any rebuild. */
static void ph_context(PhBuf *b,const FeOptions *o){
  struct stat st;
  if(stat("/proc/self/exe",&st))fe_error((SrcLoc){0},"AIR PCH requires /proc/self/exe");
  ph_u64(b,st.st_dev);ph_u64(b,st.st_ino);ph_u64(b,st.st_size);
  ph_u64(b,st.st_ctim.tv_sec);ph_u32(b,(uint32_t)st.st_ctim.tv_nsec);
  char *cwd=getcwd(NULL,0);if(!cwd)fe_error((SrcLoc){0},"cannot determine AIR PCH working directory");
  ph_string(b,cwd);free(cwd);
  const uint32_t scalar[]={
    o->c23,o->c2y,o->gnu,o->assembler_cpp,
    o->quiet,o->no_builtin_alloca,o->werror,o->hosted,
    o->plain_char_unsigned,o->short_wchar,o->short_enums,o->no_sse,
    o->no_sse2,o->keep_comments,o->auto_var_zero,o->strict_flex_arrays,
    o->assembler_i386,o->assembler_tune_i386,o->unsigned_bitfields,
    o->reject_fp_env_pragmas,o->march_avx,o->march_avx2,
    o->march_fma,o->march_bmi,o->march_bmi2,o->march_avx512,
    o->llvm_inline_policies,o->fp_contract,o->x64_no_avx,o->no_math_errno,
    o->posit_types,o->holyc,o->jit,o->long_double_64,
    o->x64_default_ms_abi,o->warn_undef,o->error_date_time,o->pedantic_errors,
    o->warn_pedantic,o->warn_missing_declarations,o->warn_missing_prototypes,o->warn_vla,
    o->no_attributes,o->warn_strict_prototypes,o->wall,o->wextra,
    o->preprocessed_linemarkers,o->no_warn_overflow,o->no_warn_switch_range,o->no_warn_varargs,
    o->gnuc_custom,o->write_strings,o->native_musttail,o->distinct_unreachable,
    o->x64_subfeatures,o->x64_isa,o->target,o->warn_expansion_to_defined,
    o->expansion_to_defined_severity,o->unused_group,o->unused_const,o->deprecated_decl_severity,
    o->warn_c11_c23,o->warn_free_labels,o->free_label_severity,o->warn_implicit_int,
    o->implicit_int_severity,o->warn_return_type,o->return_type_severity,o->warn_missing_param_type,
    o->missing_param_type_severity,o->warn_old_style_definition,o->strict_proto_severity,o->old_style_severity,
    o->warn_c23_c2y,o->warn_implicit_function,o->implicit_function_severity,o->gnu89_inline,
    o->asm_words,o->standard_year,o->pointer_bits,o->gnuc_version[0],
    o->gnuc_version[1],o->gnuc_version[2],o->attr_warn_on,o->attr_warn_off,
    o->attr_warn_group,
  };
  ph_u32(b,(uint32_t)(sizeof scalar/sizeof *scalar));
  for(size_t i=0;i<sizeof scalar/sizeof *scalar;i++)ph_u32(b,scalar[i]);
  ph_string(b,o->sysroot?o->sysroot:"");ph_string(b,o->abi_spec?o->abi_spec:"");
  ph_string(b,o->tls_model_spec?o->tls_model_spec:"");
  ph_list(b,&o->quote_dirs);ph_list(b,&o->include_dirs);ph_list(b,&o->system_dirs);
  ph_list(b,&o->defines);ph_list(b,&o->cli_macros);ph_list(b,&o->embed_dirs);ph_list(b,&o->macro_prefix_maps);
}
static void ph_put_section(PhBuf *dest,const PhBuf *sec){ph_u32(dest,(uint32_t)sec->n);ph_bytes(dest,sec->v,sec->n);}
static uint32_t ph_sum(const unsigned char *v,size_t n){
  /* Damage detection, not authentication. Independent word lanes avoid
     serializing every load behind a byte-at-a-time multiply. */
  uint32_t a=2166136261u,b=1,c=3,d=5;
  for(;n>=16;n-=16,v+=16){
    a=(a^ph_word(v))*16777619u;b=(b^ph_word(v+4))*16777619u;
    c=(c^ph_word(v+8))*16777619u;d=(d^ph_word(v+12))*16777619u;
  }
  a=(((a*16777619u^b)*16777619u^c)*16777619u^d)*16777619u;
  for(size_t i=0;i<n;i++)a=(a^v[i])*16777619u;
  return a;
}
static void ph_write(const char *dst,PhBuf *data){
  const char *tmp=join(dst,".tmp.XXXXXX");
  int fd=mkstemp((char *)tmp);if(fd<0)fe_error((SrcLoc){0},"cannot create AIR PCH: %s",strerror(errno));
  FILE *f=fdopen(fd,"wb");if(!f){close(fd);unlink(tmp);fe_error((SrcLoc){0},"cannot open AIR PCH output");}
  bool ok=fwrite(data->v,1,data->n,f)==data->n;
  if(fclose(f)||!ok||rename(tmp,dst)){unlink(tmp);fe_error((SrcLoc){0},"cannot publish AIR PCH: %s",strerror(errno));}
}
static void pch_create(PP *p,const char *path,Tokens *out){
  FePchBuild b={0};PhBuf ctx={0},body={0},file={0};
  ph_context(&ctx,p->opt);
  unsigned before=fe_diagnostic_count();p->pch=&b;
  process(p,path,NULL,path[0]=='/'?INCLUDE_NO_ORIGIN:INCLUDE_SOURCE_DIR,out,false,false,NULL,-1,-1);
  p->pch=NULL;
  if(fe_diagnostic_count()!=before||fe_semantic_failed()||p->bad_quote)
    fe_error((SrcLoc){0},"AIR PCH prefix emitted diagnostics; use the ordinary header");
  ph_put_section(&body,&ctx);
  ph_u32(&body,b.printable_pragma?1+(unsigned)p->opt->emit_pragmas+2*(unsigned)p->opt->parse_target_pragmas:0);
  ph_u32(&body,(uint32_t)b.file_n);
  struct stat dest;bool exists=!stat(p->opt->pch_save,&dest);
  for(size_t i=0;i<b.file_n;i++){
    PhSource *f=&b.files[i];
    if(exists&&file_key_eq(file_key_from_stat(&dest),f->key))
      fe_error((SrcLoc){0},"PCH destination aliases a source header");
    ph_u32(&body,ph_name(&b,f->path));ph_u64(&body,f->key.dev);ph_u64(&body,f->key.ino);
    ph_u32(&body,(uint32_t)f->len);ph_bytes(&body,f->bytes,f->len);
    Guard *g=guarded(p,f->key);ph_u32(&body,ph_name(&b,g?g->name:NULL));ph_u32(&body,once_has(p,f->key));
  }
  ph_u32(&body,(uint32_t)p->inc_cache.len);
  for(size_t i=0;i<p->inc_cache.cap;i++){
    IncludeCacheEntry *e=p->inc_cache.slots+i;if(!e->name)continue;
    ph_u32(&body,ph_name(&b,e->origin));ph_u32(&body,ph_name(&b,e->name));
    ph_u32(&body,e->angle|(e->next<<1));ph_u32(&body,(uint32_t)(e->skip+2));
    ph_u32(&body,ph_name(&b,e->path));
    if(e->found){ph_u32(&body,(uint32_t)(e->found_idir+2));ph_u64(&body,e->key.dev);ph_u64(&body,e->key.ino);}
  }
  ph_u32(&body,(uint32_t)p->opt->dependencies.len);
  for(size_t i=0;i<p->opt->dependencies.len;i++)ph_u32(&body,ph_name(&b,p->opt->dependencies.data[i]));
  ph_u32(&body,p->counter);ph_u32(&body,b.action_n);ph_put_section(&body,&b.actions);
  ph_u32(&body,(uint32_t)out->len);for(size_t i=0;i<out->len;i++)ph_tok(&b,&body,out->data[i]);
  ph_bytes(&file,ph_magic,sizeof ph_magic);ph_u32(&file,(uint32_t)b.name_n);
  ph_put_section(&file,&b.dictionary);ph_u32(&file,(uint32_t)b.atom_n);
  ph_put_section(&file,&b.atoms);ph_put_section(&file,&body);
  uint32_t sum=ph_sum(file.v,file.n);ph_u32(&file,sum);
  ph_write(p->opt->pch_save,&file);
  free(file.v);free(body.v);free(ctx.v);free(b.actions.v);free(b.atoms.v);free(b.slots);free(b.dictionary.v);free(b.names);free(b.files);
}
static unsigned char *ph_read_file(const char *path,size_t *len){
  int fd=open(path,O_RDONLY|O_NONBLOCK);struct stat st;
  if(fd<0)fe_error((SrcLoc){0},"cannot open AIR PCH %s: %s",path,strerror(errno));
  if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<24||st.st_size>PCH_LIMIT){
    close(fd);ph_bad();}
  size_t n=(size_t)st.st_size,off=0;unsigned char *v=ph_resize(NULL,n,1);
  while(off<n){
    ssize_t got=read(fd,v+off,n-off);if(got<0&&errno==EINTR)continue;
    if(got<=0){close(fd);ph_bad();}off+=(size_t)got;
  }
  unsigned char last;ssize_t left;
  do{left=read(fd,&last,1);}while(left<0&&errno==EINTR);
  if(close(fd)||left)ph_bad();
  *len=n;return v;
}
/* Compare the actual regular file through an open descriptor. Timestamps
 * alone cannot prove content identity, and stat-then-open can see two inodes.
 * Header probes are re-resolved separately, including negative results. */
static void ph_check_file(const char *path,FileKey key,const unsigned char *expected,size_t n){
  int fd=open(path,O_RDONLY|O_NONBLOCK);struct stat st;size_t off=0;
  bool ok=fd>=0&&!fstat(fd,&st)&&S_ISREG(st.st_mode)&&(uint64_t)st.st_size==n&&
      file_key_eq(key,file_key_from_stat(&st));
  unsigned char buf[8192];
  while(ok&&off<n){
    size_t take=n-off;if(take>sizeof buf)take=sizeof buf;
    ssize_t got=read(fd,buf,take);if(got<0&&errno==EINTR)continue;
    if(got<=0||memcmp(buf,expected+off,(size_t)got))ok=false;else off+=(size_t)got;
  }
  if(fd>=0&&close(fd))ok=false;
  if(!ok)fe_error((SrcLoc){0},"stale AIR PCH input: %s",path);
}
static void pch_load(PP *p,Tokens *out){
  size_t n=0;unsigned char *file=ph_read_file(p->opt->pch_load,&n);
  PhRead checksum={file+n-4,file+n},r={file,file+n-4};
  if(memcmp(ph_take(&r,8),ph_magic,8)||ph_sum(file,n-4)!=ph_get(&checksum))ph_bad();
  uint32_t nd=ph_count(&r,PCH_MAX_NAMES,0);PhRead dict=ph_section(&r);
  if(nd>(size_t)(dict.end-dict.p)/5)ph_bad();
  PhStrings strings={.v=calloc((size_t)nd+1,sizeof(PhEntry)),.n=nd};
  if(!strings.v)fe_error((SrcLoc){0},"out of memory");
  for(size_t i=1;i<=nd;i++){
    uint32_t z=ph_get(&dict);if(z>=PCH_LIMIT)ph_bad();
    const unsigned char *s=ph_take(&dict,(size_t)z+1);
    if(s[z]||memchr(s,0,z))ph_bad();
    strings.v[i]=(PhEntry){fe_spell_save((const char *)s,z),NULL,z};
  }
  if(dict.p!=dict.end)ph_bad();
  ph_read_atoms(&r,&strings);PhRead body=ph_section(&r);if(r.p!=r.end)ph_bad();
  PhRead ctx=ph_section(&body);PhBuf current={0};ph_context(&current,p->opt);
  if((size_t)(ctx.end-ctx.p)!=current.n||memcmp(ctx.p,current.v,current.n))
    fe_error((SrcLoc){0},"incompatible AIR PCH compiler, working directory, macros, search paths or options");
  free(current.v);
  unsigned mode=ph_get(&body);
  if(mode>4)ph_bad();
  if(mode&&mode!=1+(unsigned)p->opt->emit_pragmas+2*(unsigned)p->opt->parse_target_pragmas)
    fe_error((SrcLoc){0},"AIR PCH contains mode-dependent pragma output; regenerate with matching -E mode");
  uint32_t files=ph_count(&body,PCH_MAX_FILES,32);if(!files)ph_bad();
  for(size_t i=0;i<files;i++){
    const char *path=ph_text(&body,&strings);FileKey key={0};
    key.valid=true;key.dev=ph_get64(&body);key.ino=ph_get64(&body);
    PhRead source=ph_section(&body);ph_check_file(path,key,source.p,(size_t)(source.end-source.p));
    uint32_t name=ph_get(&body),once=ph_get(&body);
    if(name>nd||once>1)ph_bad();
    if(once)once_add(p,key);
    if(name&&!guarded(p,key)){
      unsigned bucket=file_key_hash(key)&(GUARD_BUCKETS-1);
      Guard *g=pp_lifetime_alloc(p,sizeof *g);*g=(Guard){key,strings.v[name].s,p->guards[bucket]};
      p->guards[bucket]=g;
    }
  }
  uint32_t queries=ph_count(&body,PCH_MAX_NAMES,20);
  size_t dirs=p->opt->quote_dirs.len+p->opt->include_dirs.len+p->opt->system_dirs.len;
  for(size_t i=0;i<queries;i++){
    const char *origin=ph_text(&body,&strings),*name=ph_text(&body,&strings);
    uint32_t flags=ph_get(&body),skip=ph_get(&body),result=ph_get(&body);
    if(flags>3||skip>dirs+2||skip>INT_MAX||result>nd)ph_bad();
    const char *actual=NULL;int idir=INCLUDE_NO_ORIGIN;FileKey key={0};
    bool found=resolve(p,origin,name,(flags&1)!=0,(flags&2)!=0,(int)skip-2,&idir,&actual,&key,NULL,NULL);
    bool match=found==(result!=0);
    if(result){
      uint32_t want_dir=ph_get(&body);uint64_t dev=ph_get64(&body),ino=ph_get64(&body);
      match=match&&actual&&!strcmp(actual,strings.v[result].s)&&want_dir==(uint32_t)(idir+2)&&
            key.valid&&key.dev==dev&&key.ino==ino;
    }
    if(!match)fe_error((SrcLoc){0},"stale AIR PCH include search: %s",name);
  }
  uint32_t deps=ph_count(&body,PCH_MAX_NAMES,4);
  for(size_t i=0;i<deps;i++)dep_add(p,ph_text(&body,&strings));
  p->counter=ph_get(&body);
  uint32_t na=ph_count(&body,PCH_MAX_NAMES,0);PhRead acts=ph_section(&body);
  if(na>(size_t)(acts.end-acts.p)/20)ph_bad();
  Tokens line={0};
  p->pch_file=file;p->pch_atoms=strings.atoms;bool leased=false;
  for(size_t i=0;i<na;i++){
    uint32_t action=ph_get(&acts),len=ph_count(&acts,PCH_LIMIT/sizeof(Tok),12);
    if(!len||action>2||(action==1&&len!=1)||(action==2&&len<3))ph_bad();
    size_t prefix=action==0?ph_packed_prefix(&acts,&strings,len):0;
    line.len=0;fe_reserve_tokens(&line,prefix?prefix:len);
    if(prefix){
      ph_read_tokens(&acts,&strings,line.data,prefix);line.len=prefix;
      const unsigned char *packed=ph_take(&acts,(len-prefix)*12);
      define_impl(p,line.data,prefix,line.data[0].loc,false,packed,len-prefix);
      leased=true;continue;
    }
    ph_read_tokens(&acts,&strings,line.data,len);line.len=len;
    if(line.data[0].kind!=T_IDENT)ph_bad();
    if(action==2){
      if(!fe_eq(line.data[1],"GCC"))ph_bad();
      (void)x64_pragma(p,line.data+1,len-1,line.data[0].loc);
    }else if(action==1)remove_macro(p,line.data[0].text);
    else define(p,line.data,len,line.data[0].loc,false);
  }
  free(line.data);if(acts.p!=acts.end)ph_bad();
  uint32_t nt=ph_count(&body,PCH_LIMIT/sizeof(Tok),12);
  fe_reserve_tokens(out,nt);
  if(nt)ph_read_tokens(&body,&strings,out->data+out->len,nt);
  out->len+=nt;
  if(body.p!=body.end)ph_bad();
  free(strings.v);
  /* No dormant body borrows these buffers on the ordinary replay path. */
  if(!leased){free(p->pch_atoms);p->pch_atoms=NULL;free(p->pch_file);p->pch_file=NULL;}
}
#else
static void materialize_macro_body(PP *p,Macro *m){(void)p;(void)m;abort();}
static void ph_unavailable(void);
static void pch_pragma_mode(PP *p){(void)p;}
static void pch_target(PP *p,Tok a,const Tok *t,size_t n){(void)p;(void)a;(void)t;(void)n;ph_unavailable();}
static void ph_unavailable(void){fe_error((SrcLoc){0},"AIR PCH requires a native Linux host");}
static char *pch_input(PP *p,const char *s,FileKey k,int fd){(void)p;(void)s;(void)k;(void)fd;ph_unavailable();return NULL;}
static void pch_macro(PP *p,const Tok *t,size_t n,bool u){(void)p;(void)t;(void)n;(void)u;ph_unavailable();}
static void pch_create(PP *p,const char *s,Tokens *t){(void)p;(void)s;(void)t;ph_unavailable();}
static void pch_load(PP *p,Tokens *t){(void)p;(void)t;ph_unavailable();}
#endif
