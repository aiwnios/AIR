/* The tokenizer handles preprocessing tokens, not C constants. In particular,
   0x1e+v is a single pp-number; its interpretation belongs to a later phase. */
#include "fe.h"
#include "air/lex.h"
#include "air/lex_class_span.h"
#include <stdlib.h>
#include <string.h>

static bool digit(int c) { return c >= '0' && c <= '9'; }
static int hexval(int c) {
  if (digit(c)) return c-'0';
  if (c >= 'a' && c <= 'f') return c-'a'+10;
  if (c >= 'A' && c <= 'F') return c-'A'+10;
  return -1;
}

/* The line index has one entry per physical line, not per input byte. A
   splice starts a physical line at the same logical offset where the slash
   was removed. Multiple consecutive splices may have identical offsets. */
typedef struct { size_t *off, count, length; char *text; const char *borrowed; } Source;
static Source prepare(const char *src) {
  size_t n=strlen(src),i=0,k=0,cap=16;
  if (n>=3 && memcmp(src,"\xef\xbb\xbf",3)==0) i=3;
  /* Without CR normalization or a line splice, logical and physical
     offsets coincide. Use memchr('\\') (SIMD-accelerated) instead of strstr
     to avoid scanning the file byte-by-byte when checking for \\\n splices. */
  if (!memchr(src+i,'\r',n-i)) {
    const char *p=src+i,*end=src+n;
    bool has_splice=false;
    while (p<end) {
      const char *bs=memchr(p,'\\',(size_t)(end-p));
      if (!bs) break;
      if (bs+1<end && bs[1]=='\n') { has_splice=true; break; }
      p=bs+1;
    }
    if (!has_splice) return (Source){.borrowed=src+i,.length=n-i};
  }
  Source s={.off=malloc(cap*sizeof(size_t)),.text=malloc(n+1)};
  if (!s.off || !s.text) fe_error((SrcLoc){0},"out of memory");
  s.off[s.count++]=0;
  while (i<n) {
    /* Only the last byte before a physical line ending can splice. */
    size_t len=strcspn(src+i,"\r\n");
    bool splice=i+len<n && len && src[i+len-1]=='\\';
    memcpy(s.text+k,src+i,len-splice);
    k+=len-splice;
    i+=len;
    if(i==n) break;
    if(src[i++]=='\r' && src[i]=='\n') ++i;
    if(!splice) s.text[k++]='\n';
    if(s.count==cap) { cap*=2; size_t *grown=realloc(s.off,cap*sizeof(size_t)); if(!grown) fe_error((SrcLoc){0},"out of memory"); s.off=grown; }
    s.off[s.count++]=k;
  }
  s.text[k]='\0'; s.length=k; return s;
}

static bool scalar(uint32_t c) { return c<=0x10ffff && !(c>=0xd800 && c<=0xdfff); }
/* Returns the UTF-8 byte length, rejecting overlong encodings, surrogates,
   and truncation without reading beyond the terminating zero. */
static unsigned decode(const char *p, uint32_t *value) {
  unsigned char c=(unsigned char)*p;
  unsigned n = c>=0xc2 && c<=0xdf ? 2 : c>=0xe0 && c<=0xef ? 3 : c>=0xf0 && c<=0xf4 ? 4 : 0;
  if (!n) return 0;
  uint32_t u=c & ((1u<<(7-n))-1);
  for(unsigned j=1;j<n;j++) {
    c=(unsigned char)p[j]; if((c&0xc0)!=0x80) return 0;
    u=(u<<6) | (c&63);
  }
  if(!scalar(u) || (n==3 && u<0x800) || (n==4 && u<0x10000)) return 0;
  *value=u; return n;
}

/* C23 identifiers use Unicode XID_Start/XID_Continue. These compact range
   tables are derived from Unicode character properties, not another lexer. */
#include "lex_xid.inc"
#include "lex_nfc.inc"
static bool in_ranges(uint32_t c,const XidRange *r,size_t n) {
  size_t lo=0; while(lo<n) { size_t m=lo+(n-lo)/2; if(c<r[m].lo)n=m; else if(c>r[m].hi)lo=m+1; else return true; } return false;
}
/* The shared lexer owns the ASCII identifier alphabet. Only backslashes
   and high bytes require the Unicode decoder and XID range searches. */
static size_t extended_idunit(const char *p,bool initial,SrcLoc loc,bool assembler_cpp) {
  unsigned c=(unsigned char)*p; uint32_t value=0; size_t len=0;
  if(!assembler_cpp && c=='\\' && (p[1]=='u' || p[1]=='U')) {
    unsigned n=p[1]=='u'?4:8; len=2;
    for(unsigned i=0;i<n;++i) {
      int v=hexval((unsigned char)p[len]); if(v<0) fe_error(loc,"malformed universal character name");
      value=(value<<4)|(unsigned)v; ++len;
    }
    if(!scalar(value) || value<0xa0) fe_error(loc,"invalid universal character name in identifier");
  } else if(c>=128) {
    len=decode(p,&value); if(!len)fe_error(loc,"invalid UTF-8 sequence");
  } else return 0;
  bool valid=in_ranges(value,xid_start,sizeof xid_start/sizeof *xid_start);
  if(!valid && !initial) valid=in_ranges(value,xid_more,sizeof xid_more/sizeof *xid_more);
  return valid?len:0;
}

/* Adapter from the shared lexer's extended-unit hook to this frontend's
   Unicode/UCN validation. */
typedef struct { SrcLoc loc; bool assembler_cpp; } ExtIdCtx;
static size_t ext_idunit_cb(const char *p, int initial, void *ctx) {
  ExtIdCtx *c = ctx;
  return extended_idunit(p, initial, c->loc, c->assembler_cpp);
}

/* A literal header is one phase-3 preprocessing token; its contents are
   neither C tokens nor candidates for macro expansion. Macro-produced header
   names are assembled separately after replacement in pp.c. */
static bool contextual_header(const Tokens *v, size_t bol) {
  size_t end = v->len;
  if (end < bol+2 || !fe_eq(v->data[bol],"#"))
    return false;
  size_t op_idx=bol+1;
  while(op_idx<end && v->data[op_idx].kind==T_COMMENT)++op_idx;
  if(op_idx==end)return false;
  Tok op=v->data[op_idx];
  size_t arg=op_idx+1;
  while(arg<end && v->data[arg].kind==T_COMMENT)++arg;
  if(arg==end && (fe_eq(op,"include") || fe_eq(op,"embed") ||
                  fe_eq(op,"include_next") || fe_eq(op,"import")))
    return true;
  if (!(fe_eq(op,"if") || fe_eq(op,"elif")))return false;
  size_t last=end;
  while(last>arg && v->data[last-1].kind==T_COMMENT)--last;
  if(last==arg || !fe_eq(v->data[--last],"("))return false;
  while(last>arg && v->data[last-1].kind==T_COMMENT)--last;
  if(last==arg)return false;
  Tok query=v->data[last-1];
  return fe_eq(query,"__has_include") || fe_eq(query,"__has_embed") ||
         fe_eq(query,"__has_include_next");
}

/* Tok records can be moved or discarded while token spellings are still
 * referenced by macros, diagnostic paths and the AST. Keep stable, packed
 * NUL-terminated bytes; reserve on demand, not proportional to huge comments.
 * A short synthetic input (e.g. ##) must not commit an entire page. */
/* Single-byte ASCII tokens account for ~44% of all tokens; reuse immutable
   2-byte strings in .rodata so they never touch SpellPool or memcpy. */
#define FE_C4(x) {(char)(x),0},{(char)((x)+1),0},{(char)((x)+2),0},{(char)((x)+3),0}
#define FE_C16(x) FE_C4(x),FE_C4((x)+4),FE_C4((x)+8),FE_C4((x)+12)
static const char single_byte_text[128][2]={
  FE_C16(0),FE_C16(16),FE_C16(32),FE_C16(48),
  FE_C16(64),FE_C16(80),FE_C16(96),FE_C16(112)
};
#undef FE_C16
#undef FE_C4

typedef struct { char *next; size_t left, chunk; } SpellPool;
static const char *save_spelling(SpellPool *pool,const char *s,size_t n) {
  if(n==SIZE_MAX)fe_error((SrcLoc){0},"token too large");
  size_t need=n+1;
  if(pool->left<need) {
    pool->left=need>pool->chunk?need:pool->chunk;
    pool->next=malloc(pool->left);
    if(!pool->next)fe_error((SrcLoc){0},"out of memory");
  }
  char *out=pool->next;
  memcpy(out,s,n); out[n]=0;
  pool->next+=need; pool->left-=need;
  return out;
}

/* 1 = ASCII identifier-start [A-Za-z_], 2 = ASCII digit [0-9]. */
static const unsigned char lex_char_tab[256] = {
  ['0']=2,['1']=2,['2']=2,['3']=2,['4']=2,['5']=2,['6']=2,['7']=2,['8']=2,['9']=2,
  ['A']=1,['B']=1,['C']=1,['D']=1,['E']=1,['F']=1,['G']=1,['H']=1,['I']=1,['J']=1,
  ['K']=1,['L']=1,['M']=1,['N']=1,['O']=1,['P']=1,['Q']=1,['R']=1,['S']=1,['T']=1,
  ['U']=1,['V']=1,['W']=1,['X']=1,['Y']=1,['Z']=1,['_']=1,
  ['a']=1,['b']=1,['c']=1,['d']=1,['e']=1,['f']=1,['g']=1,['h']=1,['i']=1,['j']=1,
  ['k']=1,['l']=1,['m']=1,['n']=1,['o']=1,['p']=1,['q']=1,['r']=1,['s']=1,['t']=1,
  ['u']=1,['v']=1,['w']=1,['x']=1,['y']=1,['z']=1,
};

Tokens fe_lex_source(const char *path,const char *input,bool assembler_cpp,bool keep_comments) {
  Source s=prepare(input); size_t i=0,line=0,bol=0; Tokens v={0}; bool spaced=false;
  /* Pre-size token storage from source length (capped at 2M tokens) to avoid
   * repeated realloc+memcpy+page-fault doublings on large TUs like sqlite3.c. */
  if(s.length>=64) {
    size_t est = s.length / 8;
    if (est > (2u << 20)) est = 2u << 20;
    fe_reserve_tokens(&v, est);
  }
  SpellPool spell={.chunk=s.length<2048?2*s.length:(s.length<16384?4096:32768)};
  const char *text=s.borrowed?s.borrowed:s.text;
  size_t next_line=s.count>1?s.off[1]:SIZE_MAX;
  size_t line_start=0;
  /* The config only depends on the dialect; extctx.loc is refreshed per
   * token instead of rebuilding both structs in the loop. */
  ExtIdCtx extctx={{path,0,0},assembler_cpp};
  AirLexConfig cfg={.dialect=AIR_LEX_DIALECT_C23,.dollar_ident=!assembler_cpp,
                    .ext_id=ext_idunit_cb,.ext_ctx=&extctx};
  for(;;) {
    while(next_line<=i) {
      ++line;
      line_start=next_line;
      next_line=line+1<s.count?s.off[line+1]:SIZE_MAX;
    }
    SrcLoc loc={path,(unsigned)line+1,(unsigned)(i-line_start)+1};
    const char *p=text+i,*q=p; unsigned char c=(unsigned char)*p;
    if(!c) {
      if(v.len && v.data[v.len-1].kind!=T_NL) fe_push(&v,(Tok){.kind=T_NL,.text="\n",.loc=loc});
      fe_push(&v,(Tok){.kind=T_EOF,.text="",.loc=loc}); break;
    }
    /* Inline ASCII fast-path for spaces, newlines, unambiguous single-char
     * punctuators, and plain ASCII identifiers (avoids external air_lex_scan
     * calls on ~85% of tokens in C headers and source files). */
    if(c==' ' || c=='\t') {
      do { ++i; } while(text[i]==' ' || text[i]=='\t');
      spaced=true; continue;
    }
    if(c=='\n') {
      fe_push(&v,(Tok){.kind=T_NL,.text="\n",.loc=loc});
      ++i;
      if(s.borrowed){ ++line; line_start=i; }
      bol=v.len; spaced=false; continue;
    }
    if(c=='(' || c==')' || c==';' || c==',' || c=='{' || c=='}' ||
       c=='[' || c==']' || c=='~') {
      Tok *t=fe_append_token(&v);
      *t=(Tok){.kind=T_PUNCT,.text=single_byte_text[c],.loc=loc,.spaced=spaced};
      ++i; spaced=false; continue;
    }
    /* High-frequency C operators & single-byte punctuators when unambiguous. */
    if(c=='=' || c=='!' || c=='*' || c=='^') {
      if(p[1]=='=') {
        static const char *const eq2[4]={"==","!=","*=","^="};
        int idx=c=='='?0:c=='!'?1:c=='*'?2:3;
        Tok *t=fe_append_token(&v);
        *t=(Tok){.kind=T_PUNCT,.text=eq2[idx],.loc=loc,.spaced=spaced};
        i+=2; spaced=false; continue;
      }
      Tok *t=fe_append_token(&v);
      *t=(Tok){.kind=T_PUNCT,.text=single_byte_text[c],.loc=loc,.spaced=spaced};
      ++i; spaced=false; continue;
    }
    if(c=='+' || c=='-' || c=='&' || c=='|') {
      unsigned char c1=(unsigned char)p[1];
      if(c1!=c && c1!='=' && !(c=='-' && c1=='>')) {
        Tok *t=fe_append_token(&v);
        *t=(Tok){.kind=T_PUNCT,.text=single_byte_text[c],.loc=loc,.spaced=spaced};
        ++i; spaced=false; continue;
      }
      if(c=='-' && c1=='>') {
        Tok *t=fe_append_token(&v);
        *t=(Tok){.kind=T_PUNCT,.text="->",.loc=loc,.spaced=spaced};
        i+=2; spaced=false; continue;
      }
    }
    if(c=='#' && p[1]!='#') {
      Tok *t=fe_append_token(&v);
      *t=(Tok){.kind=T_PUNCT,.text=single_byte_text['#'],.loc=loc,.spaced=spaced};
      ++i; spaced=false; continue;
    }
    if(c==':' && p[1]!=':' && p[1]!='>') {
      Tok *t=fe_append_token(&v);
      *t=(Tok){.kind=T_PUNCT,.text=single_byte_text[':'],.loc=loc,.spaced=spaced};
      ++i; spaced=false; continue;
    }
    if(c=='.' && !(p[1]>='0' && p[1]<='9') && p[1]!='.') {
      Tok *t=fe_append_token(&v);
      *t=(Tok){.kind=T_PUNCT,.text=single_byte_text['.'],.loc=loc,.spaced=spaced};
      ++i; spaced=false; continue;
    }
    if(c=='/' && !keep_comments) {
      if(p[1]=='/') {
        const char *nl=strchr(p+2,'\n');
        i=nl?(size_t)(nl-text):s.length;
        spaced=true; continue;
      }
      if(p[1]=='*') {
        const char *cur=p+2;
        for(;;) {
          const char *st=strchr(cur,'*');
          if(!st) fe_error(loc,"unterminated block comment");
          if(st[1]=='/') { cur=st+2; break; }
          cur=st+1;
        }
        if(s.borrowed) {
          const char *from=p+2,*nl;
          while((nl=memchr(from,'\n',(size_t)(cur-from)))!=NULL) {
            ++line; from=nl+1; line_start=(size_t)(from-text);
          }
        }
        i=(size_t)(cur-text); spaced=true; continue;
      }
    }
    if(lex_char_tab[c]==2) {
      q=p+1;
      while(lex_char_tab[(unsigned char)*q]) ++q;
      unsigned char stop=(unsigned char)*q;
      if(stop!='.' && stop!='\'' && stop!='+' && stop!='-' && stop<128) {
        size_t len=(size_t)(q-p);
        Tok *t=fe_append_token(&v);
        *t=(Tok){.kind=T_NUMBER,.text=len==1?single_byte_text[c]:save_spelling(&spell,p,len),
                 .loc=loc,.spaced=spaced};
        i+=len; spaced=false; continue;
      }
    }
    if(lex_char_tab[c]==1) {
      q=p+1;
      while(lex_char_tab[(unsigned char)*q]) ++q;
      unsigned char stop=(unsigned char)*q;
      size_t len=(size_t)(q-p);
      if(stop<128 && stop!='\\' && stop!='$' &&
         !(len<=2 && (stop=='\'' || stop=='"'))) {
        Tok *t=fe_append_token(&v);
        *t=(Tok){.kind=T_IDENT,.text=len==1?single_byte_text[c]:save_spelling(&spell,p,len),
                 .loc=loc,.spaced=spaced};
        i+=len; spaced=false; continue;
      }
    }
    extctx.loc=loc;
    AirLexToken tk;
    air_lex_scan(p,&cfg,&tk);
    if(tk.kind==AIR_LEX_SPACE) { i+=tk.len; spaced=true; continue; }
    if(tk.kind==AIR_LEX_NEWLINE) {
      fe_push(&v,(Tok){.kind=T_NL,.text="\n",.loc=loc});
      ++i;
      if(s.borrowed){ ++line; line_start=i; }
      bol=v.len; spaced=false; continue;
    }
    if(tk.kind==AIR_LEX_COMMENT) {
      if(tk.flags&AIR_LEX_F_UNTERMINATED)fe_error(loc,"unterminated block comment");
      if(keep_comments) fe_push(&v,(Tok){.kind=T_COMMENT,.text=save_spelling(&spell,p,tk.len),.loc=loc,.spaced=spaced});
      /* C23 tokens other than block comments stop before a newline.
         For borrowed text, count those hidden newlines at the consumer. */
      if(s.borrowed && p[1]=='*'){
        const char *end=p+tk.len,*from=p,*nl;
        while((nl=memchr(from,'\n',(size_t)(end-from)))!=NULL){
          ++line; from=nl+1; line_start=(size_t)(from-text);
        }
      }
      i+=tk.len; spaced=!keep_comments; continue;
    }
    if ((c=='<' || c=='"') && contextual_header(&v,bol)) {
      unsigned char closer=c=='<'?'>':'"';
      for (q=p+1; *q && *q!='\n' && *q!=closer; ++q) {}
      if (*q==closer && q!=p+1) {
        size_t len=(size_t)(q+1-p);
        fe_push(&v,(Tok){.kind=T_HEADER,.text=save_spelling(&spell,p,len),.loc=loc,.spaced=spaced});
        i+=len; spaced=false; continue;
      }
    }
    TokenKind kind;
    bool extended=false;
    size_t n=0;
    q=p+tk.len;
    switch(tk.kind) {
    case AIR_LEX_IDENT:
      kind=T_IDENT;
      extended=(tk.flags&AIR_LEX_F_EXTENDED_IDENT)!=0;
      break;
    case AIR_LEX_NUMBER: kind=T_NUMBER; break;
    case AIR_LEX_STRING: kind=T_STRING; break;
    case AIR_LEX_CHARACTER: kind=T_CHARACTER; break;
    case AIR_LEX_PUNCT: kind=T_PUNCT; break;
    case AIR_LEX_OTHER:
      /* A non-ASCII byte that is not an identifier unit: keep the original
         behavior of consuming one decoded UTF-8 character as punctuation. */
      kind=T_PUNCT;
      { uint32_t u; n=decode(p,&u); if(!n)fe_error(loc,"invalid UTF-8 sequence"); q=p+n; }
      break;
    default: kind=T_PUNCT; break; /* EOF was handled above. */
    }
    size_t len=(size_t)(q-p);
    Tok *t=fe_append_token(&v);
    *t=(Tok){.kind=kind,.loc=loc,.spaced=spaced};
    if(extended)validate_name(t,p,len);
    if(!t->text)t->text=len==1 && c<128 ? single_byte_text[c] : save_spelling(&spell,p,len);
    i+=len; spaced=false;
  }
  free(s.text); free(s.off); return v;
}

Tokens fe_lex_mode(const char *path,const char *input,bool assembler_cpp) {
  return fe_lex_source(path,input,assembler_cpp,false);
}

Tokens fe_lex(const char *path,const char *input) {
  return fe_lex_mode(path,input,false);
}

/* Re-emission is also used after expansion, when two neighboring tokens can
   have come from unrelated replacement lists. Keep function-like macro names
   adjacent to their ( when printing raw tokens, but do not accidentally paste
   tokens, form a comment, or build an ellipsis from separate dots. */
/* Multi-byte spellings for serializer boundary checks; the lexer fast path
   above recognizes the same set. */
static const char *const longpunct[]={"%:%:","...","<<=",">>=","->","++","--","<<",">>","<=",">=","==","!=","&&","||","*=","/=","%=","+=","-=","&=","^=","|=","##","<:",":>","<%","%>","%:","::"};
bool fe_tokens_need_separator(const Tok *a,const Tok *b,unsigned dots) {
  const char *x=a->text, *y=b->text;
  if(a->kind==T_IDENT) {
    /* A dot-led pp-number cannot continue an identifier. Keep source
       adjacency for consumers such as ld's LINUX_2.6 version node. A
       digit-led number still needs separation to avoid merging tokens. */
    if(b->kind==T_IDENT || (b->kind==T_NUMBER && *y!='.')) return true;
    if((b->kind==T_STRING || b->kind==T_CHARACTER) &&
      (!strcmp(x,"u") || !strcmp(x,"U") || !strcmp(x,"L") || !strcmp(x,"u8"))) return true;
  }
  if(a->kind==T_NUMBER) {
    if(b->kind==T_IDENT || b->kind==T_NUMBER || *y=='.' || *y=='\'') return true;
    if((*y=='+' || *y=='-') && strchr("eEpP",x[strlen(x)-1])) return true;
  }
  if(a->kind==T_PUNCT) {
    if(!strcmp(x,"/") && (*y=='/' || *y=='*'))return true;
    /* Two single dots do not form a punctuation token. They must stay
       adjacent in e.g. .data..percpu, unless a third would form "...". */
    if(!strcmp(x,".") && ((dots>=2 && *y=='.') || digit((unsigned char)*y)))return true;
    /* Common delimiters like ; ( ) , { } [ ] cannot start any multi-byte punctuator. */
    switch(x[0]) {
      case '%': case '.': case '<': case '>': case '-': case '+': case '=':
      case '!': case '&': case '|': case '*': case '/': case '^': case '#': case ':': {
        size_t n=strlen(x);
        for(size_t i=0;i<sizeof longpunct/sizeof *longpunct;i++) {
          const char *p=longpunct[i]; size_t m=strlen(p);
          if(n<m && !memcmp(p,x,n) && !strncmp(y,p+n,m-n))return true;
        }
        break;
      }
      default: break;
    }
  }
  return false;
}
static void asm_source_marker(FILE *out,SrcLoc at){
  fprintf(out,"# %u \"",at.line);
  for(const char *p=at.path;*p;p++){
    if(*p=='"'||*p=='\\')fputc('\\',out);
    if(*p=='\n'||*p=='\r')fputs(*p=='\n'?"\\n":"\\r",out);
    else fputc(*p,out);
  }
  fputs("\"\n",out);
}
static void print_tokens(FILE *out,const Tokens *tokens,bool asm_debug) {
  const Tok *prev=NULL; bool explicit_nl=false; unsigned dots=0;
  const char *path=NULL;unsigned line=0;
  AirTokenVectorState state;
  AirTokenStream stream=air_token_stream_vector(&state,tokens->data,tokens->len);
  const Tok *t;
  while((t=air_token_stream_peek(&stream))!=NULL) {
    if(t->kind==T_NL) { explicit_nl=true; break; }
    air_token_stream_next(&stream);
  }
  stream=air_token_stream_vector(&state,tokens->data,tokens->len);
  while((t=air_token_stream_next(&stream))!=NULL) {
    if(t->kind==T_EOF)break;
    if(t->kind==T_PRAGMA) {
      if(prev)fputc('\n',out);
      fprintf(out,"#pragma %s\n",t->text);
      prev=NULL; dots=0; line++; continue;
    }
    if(t->kind==T_NL) { fputc('\n',out); prev=NULL; dots=0; line++;continue; }
    if(prev) {
      if(!explicit_nl && (t->source_start || prev->loc.line!=t->loc.line || (prev->loc.path!=t->loc.path &&
         prev->loc.path && t->loc.path && strcmp(prev->loc.path,t->loc.path)!=0))) {fputc('\n',out);prev=NULL;dots=0;line++;}
      else if(t->spaced || fe_tokens_need_separator(prev,t,dots)){fputc(' ',out);dots=0;}
    }
    if(asm_debug&&!prev&&t->loc.path&&t->loc.line&&
       (!path||strcmp(path,t->loc.path)||line!=t->loc.line)){
      asm_source_marker(out,t->loc);
      path=t->loc.path;line=t->loc.line;
    }
    fputs(fe_spelling(*t),out); prev=t;
    dots=t->kind==T_PUNCT&&!strcmp(t->text,".") ? dots+1 : 0;
  }
  if(prev)fputc('\n',out);
}
void fe_print_tokens(FILE *out,const Tokens *tokens){print_tokens(out,tokens,false);}
void fe_print_asm_debug_tokens(FILE *out,const Tokens *tokens){print_tokens(out,tokens,true);}
