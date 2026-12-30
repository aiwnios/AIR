/* Typed spans for generated native objects. Metadata and user .s files go
 * through the ordinary parser; no source spelling can manufacture a span.
 * Own the payload: AIR frees its per-function code/relocations immediately
 * after emission. IPRA can then splice buffers in the final layout order. */
typedef struct AirIasChunk {
  size_t text_at, data_at, size;
  int64_t addend;
  AirIasReloc32 type; /* zero is a constant byte run */
} AirIasChunk;

static int stream_reserve(void **array,size_t *cap,size_t count,size_t extra,size_t elem) {
  if(extra>SIZE_MAX/elem-count)return 0;
  size_t need=count+extra;
  if(need<=*cap)return 1;
  size_t n=*cap && *cap<=SIZE_MAX/elem/2 ? *cap*2 : need;
  if(n<need)n=need;
  void *p=realloc(*array,n*elem);
  if(!p)return 0;
  *array=p;*cap=n;return 1;
}

static int stream_add(AirIasStream *s,size_t at,AirIasReloc32 type,int64_t addend,
                      const void *data,size_t n) {
  if(!s||!data||!n||(s->count&&at<s->chunks[s->count-1].text_at))return 0;
  void *chunks=s->chunks,*payload=s->data;
  if(!stream_reserve(&chunks,&s->capacity,s->count,1,sizeof(AirIasChunk)))return 0;
  s->chunks=chunks;
  if(!stream_reserve(&payload,&s->allocated,s->used,n,1))return 0;
  s->data=payload;
  s->chunks[s->count++]=(AirIasChunk){at,s->used,n,addend,type};
  memcpy(s->data+s->used,data,n);s->used+=n;return 1;
}

int air_ias_stream_bytes(AirIasStream *s,size_t at,const void *p,size_t n) {
  return !n || stream_add(s,at,0,0,p,n);
}

int air_ias_stream_reloc32(AirIasStream *s,size_t at,AirIasReloc32 type,
                           const char *name,int64_t addend) {
  if(type<AIR_IAS_PC32 || type>AIR_IAS_REX_GOTPCRELX || !name || !*name)return 0;
  return stream_add(s,at,type,addend,name,strlen(name)+1);
}

int air_ias_stream_join(AirIasStream *s,size_t base,const AirIasStream *p) {
  if(!p->count)return 1;
  if(s==p || base>SIZE_MAX-p->chunks[p->count-1].text_at ||
     (s->count && base+p->chunks[0].text_at<s->chunks[s->count-1].text_at))return 0;
  void *chunks=s->chunks,*payload=s->data;
  if(!stream_reserve(&chunks,&s->capacity,s->count,p->count,sizeof(AirIasChunk)))return 0;
  s->chunks=chunks;
  if(!stream_reserve(&payload,&s->allocated,s->used,p->used,1))return 0;
  s->data=payload;
  for(size_t i=0;i<p->count;i++) {
    AirIasChunk c=p->chunks[i];
    c.text_at+=base;c.data_at+=s->used;
    s->chunks[s->count++]=c;
  }
  memcpy(s->data+s->used,p->data,p->used);s->used+=p->used;return 1;
}

void air_ias_stream_dispose(AirIasStream *s) {
  free(s->data);free(s->chunks);*s=(AirIasStream){0};
}

static void emit_stream_chunk(As *a,const AirIasStream *s,const AirIasChunk *c) {
  if(a->capture_depth||a->cond_depth)
    die(a,-1,"binary span inside assembly macro or conditional");
  const unsigned char *p=s->data+c->data_at;
  if(!c->type){append_data(a,p,c->size,0);return;}
  if(a->machine!=EM_X86_64)die(a,-1,"AMD64 fixup in a foreign object");
  static const unsigned kind[]={0,R_X86_64_PC32,R_X86_64_PLT32,R_X86_64_32,
                                  R_X86_64_32S,R_X86_64_TLSGD,R_X86_64_TPOFF32,
                                  R_X86_64_GOTTPOFF,R_X86_64_REX_GOTPCRELX};
  if(c->size>NAMEMAX)die(a,1,"symbol too long");
  for(size_t i=0;i+1<c->size;i++)if(p[i]<32||p[i]==127)
    die(a,-1,"control character in symbol");
  int id=symbol(a,(const char*)p);
  Symbol *sym=&a->sym[id];
  if(sym->aliased && absolute_expr(&sym->alias))
    die(a,1,"unsupported explicit relocation expression");
  sym->referenced=1;
  fixup(a,(Expr){id,-1,(uint64_t)c->addend,0},kind[c->type],4,
        a->sec[a->current].s.size,1);
  append_data(a,NULL,4,0);
}
