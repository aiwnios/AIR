/* Preprocessing gates deliberately do not link a parser, IR, emitter, driver
 * fallback or linker. This test harness has only the options used below. */
#include "fe.h"
#include <stdlib.h>
#include <string.h>
#if FE_HOST_ASAN
# include <sanitizer/asan_interface.h>
#endif
static int arena_probe(void) {
  /* Grow many chunks, force dedicated allocations and verify stable pointers,
   * max alignment, and fresh zeroed bytes after every growth. */
  enum { N=4096 };
  unsigned char *ptr[N];
  size_t len[N];
  for(size_t i=0;i<N;i++){
    len[i]=i%257+1;
    if(i==32)len[i]=(size_t)2<<20;
    if(i==64)len[i]=65537;
    ptr[i]=fe_ast_alloc(len[i]);
    if((uintptr_t)ptr[i]%_Alignof(max_align_t))return 1;
#if FE_HOST_ASAN
    if(__asan_address_is_poisoned(ptr[i]) ||
       __asan_address_is_poisoned(ptr[i]+len[i]-1) ||
       !__asan_address_is_poisoned(ptr[i]+len[i]))return 4;
#endif
    for(size_t j=0;j<len[i];j++)if(ptr[i][j])return 2;
    memset(ptr[i],(int)(i%251+1),len[i]);
  }
  for(size_t i=0;i<N;i++)for(size_t j=0;j<len[i];j++)
    if(ptr[i][j]!=(unsigned char)(i%251+1))return 3;
  return 0;
}
static int token_layout_probe(void) {
  /* Normal and same-site expansion tokens retain the original cached hash;
   * divergent locations retain every coordinate and payload bit. */
  if(sizeof(void*)==8 && sizeof(Tok)!=32)return 10;
  Tok t={.kind=T_IDENT,.hash=UINT32_MAX,.text="a",.loc={"source",4,9}};
  if(fe_token_hash(&t)!=UINT32_MAX||fe_token_expansion_line(&t)||
     fe_token_expansion_column(&t))return 11;
  fe_token_set_expansion(&t,4,9);
  if(fe_token_hash(&t)!=UINT32_MAX||t.expansion_kind!=FE_EXP_SAME)return 12;
  fe_token_relocate(&t,(SrcLoc){"other",3,6});
  if(fe_token_hash(&t)!=UINT32_MAX||fe_token_expansion_line(&t)!=4||
     fe_token_expansion_column(&t)!=9)return 13;
  fe_token_set_expansion(&t,UINT32_MAX,UINT32_MAX-1u);
  Tok old=t;
  fe_token_set_hash(&t,17);
  if(fe_token_hash(&old)!=UINT32_MAX||fe_token_hash(&t)!=17||
     fe_token_expansion_line(&t)!=UINT32_MAX||
     fe_token_expansion_column(&t)!=UINT32_MAX-1u)return 14;
  size_t before=fe_token_expansion_count();
  Tok again=t;
  fe_token_set_expansion(&again,UINT32_MAX,UINT32_MAX-1u);
  if(fe_token_expansion_count()!=before)return 15;
  for(unsigned i=0;i<8192;i++){
    Tok v={.hash=i,.loc={"source",1,1}};
    fe_token_set_expansion(&v,UINT32_MAX-i,i+2);
    if(fe_token_hash(&v)!=i||fe_token_expansion_line(&v)!=UINT32_MAX-i||
       fe_token_expansion_column(&v)!=i+2)return 16;
  }
  if(fe_token_hash(&old)!=UINT32_MAX||fe_token_expansion_line(&old)!=UINT32_MAX||
     fe_token_expansion_column(&old)!=UINT32_MAX-1u)return 17;
  fe_token_set_expansion(&old,0,0);
  if(fe_token_hash(&old)!=UINT32_MAX||old.expansion_kind!=FE_EXP_NONE)return 18;

  /* A reused line buffer need not contain zeroes. Plain lexing must initialize
   * all logical token metadata, for spaced and unspaced tokens alike. */
  const char *spelling[]={"alpha","+","12",";"};
  const unsigned kind[]={T_IDENT,T_PUNCT,T_NUMBER,T_PUNCT};
  const unsigned col[]={1,6,8,10};
  Tok slots[8];
  memset(slots,0xff,sizeof slots);
  Tokens line={.data=slots,.cap=8};
  FeLexCursor cur;
  fe_lex_cursor_init(&cur,"reuse.c","alpha+ 12;\n",false,false);
  unsigned end=0;
  if(!fe_lex_next_line(&cur,&line,NULL,0,NULL,&end)||line.len!=4)return 19;
  for(unsigned i=0;i<4;i++){
    const Tok *v=&line.data[i];
    if(v->kind!=kind[i]||v->spaced!=(i==2)||v->pack||v->x64_isa||
       v->source_start||v->system_header||v->has_spelling||v->unused_flags||
       v->expansion_kind!=FE_EXP_NONE||strcmp(v->text,spelling[i])||
       v->hash!=(i==0?fe_name_hash("alpha"):0)||
       strcmp(v->loc.path,"reuse.c")||v->loc.line!=1||v->loc.column!=col[i])return 20;
  }
  fe_lex_cursor_free(&cur);
  return 0;
}
/* The fast lexer must distinguish ordinary quoted replacement tokens from
 * opaque header names, including comments and canonical/digraph directives. */
static int literal_context_probe(void) {
  static const char *input =
    "#define S \"a\" \"b\\\"c\" \"this is a long string \\\\ with a quoted \\\" word\" < x >\n"
    "%:define T \"xyz\"\n"
    "#include \"not a C string\\name.h\"\n"
    "# include /*comment*/ <a b).h>\n"
    "#if __has_include(\"a (b).h\")\n"
    "%:elif __has_include_next(<y.h>)\n"
    "#line 42 \"ordinary logical name\"\n"
    "#define BAD \"unterminated\n";
  for(unsigned comments=0;comments<2;comments++){
    FeLexCursor cur;
    fe_lex_cursor_init(&cur,"literal_context.c",input,false,comments!=0);
    Tokens line={0};
    unsigned lineno=0;
    while(fe_lex_next_line(&cur,&line,NULL,0,NULL,&lineno)){
      unsigned strings=0,headers=0,angles=0,quotes=0;
      for(size_t i=0;i<line.len;i++){
        Tok *t=&line.data[i];
        strings+=t->kind==T_STRING;
        headers+=t->kind==T_HEADER;
        angles+=t->kind==T_PUNCT&&(!strcmp(t->text,"<")||!strcmp(t->text,">"));
        quotes+=t->kind==T_PUNCT&&!strcmp(t->text,"\"");
        if(t->loc.line!=lineno||strcmp(t->loc.path,"literal_context.c"))return 21;
      }
      switch(lineno){
      case 1: if(strings!=3||headers||angles!=2)return 22;break;
      case 2: case 7: if(strings!=1||headers)return 23;break;
      case 3: case 4: case 5: case 6: if(headers!=1||strings||angles)return 24;break;
      case 8: if(strings||headers||quotes!=1)return 25;break;
      default:return 26;
      }
      line.len=0;
    }
    free(line.data);
    fe_lex_cursor_free(&cur);
    if(lineno!=8)return 27;
  }
  return 0;
}
/* Exhaust the serializer's punctuation-prefix combinations, including
 * overlapping prefixes (%:%:, ... and shift assignment) and dot runs. */
static int separator_probe(void) {
  const char *punct[]={"%:%:","...","<<=",">>=","->","++","--","<<",">>",
    "<=",">=","==","!=","&&","||","*=","/=","%=","+=","-=","&=","^=","|=",
    "##","<:",":>","<%","%>","%:","::"};
  const char *single="!#%&()*+,-./:;<=>?[]^{|}~";
  char one[2]={0},two[2]={0};
  size_t multi=sizeof punct/sizeof punct[0],sc=strlen(single);
  for(unsigned i=0;i<multi+sc;i++){
    const char *x=i<multi?punct[i]:(one[0]=single[i-multi],one);
    Tok a={.kind=T_PUNCT,.text=x};
    for(unsigned j=0;j<multi+sc;j++){
      const char *y=j<multi?punct[j]:(two[0]=single[j-multi],two);
      Tok b={.kind=T_PUNCT,.text=y};
      for(unsigned dots=0;dots<4;dots++){
        bool expected=(!strcmp(x,"/")&&(y[0]=='/'||y[0]=='*')) ||
                      (!strcmp(x,".")&&dots>=2&&y[0]=='.');
        for(unsigned k=0;k<multi;k++){
          size_t n=strlen(x),m=strlen(punct[k]);
          if(n<m&&!memcmp(punct[k],x,n)&&!strncmp(y,punct[k]+n,m-n))
            expected=true;
        }
        if(fe_tokens_need_separator(&a,&b,dots)!=expected)return 28;
      }
    }
  }
  return 0;
}
int main(int argc, char **argv) {
  if(argc==2 && !strcmp(argv[1],"--arena-check"))return arena_probe();
  if(argc==2 && !strcmp(argv[1],"--token-layout-check")){int r=token_layout_probe();if(r)return r;r=literal_context_probe();return r?r:separator_probe();}
  FeOptions o = {.c23 = true, .hosted = true, .gnu = true};
  const char *in = NULL;
  bool tokens = false, raw = false, deps = false, token_state = false;
  fe_strpush(&o.defines, "__AIRCC__=1");
  for (int i = 1; i < argc; ++i) {
    const char *s = argv[i];
    if (!strcmp(s, "--emit-pch") && i + 1 < argc)
      o.pch_save = argv[++i];
    else if (!strcmp(s, "-include-pch") && i + 1 < argc)
      o.pch_load = argv[++i];
    else if (!strcmp(s, "--token-state")) token_state = true;
    else if (!strcmp(s, "--deps"))
      deps = true;
    else if (!strcmp(s, "--tokens"))
      tokens = true;
    else if (!strcmp(s, "--read-tokens"))
      tokens = raw = true;
    else if (!strcmp(s, "-E"))
      o.emit_pragmas = true;
    else if (!strcmp(s, "-P"))
      continue;
    else if (!strcmp(s, "-dM"))
      o.dump_macros = true;
    else if (!strcmp(s, "-x") && i + 1 < argc && !strcmp(argv[i + 1], "c"))
      i++;
    else if (!strcmp(s, "-I") && i + 1 < argc)
      fe_strpush(&o.include_dirs, argv[++i]);
    else if (!strncmp(s, "-I", 2) && s[2])
      fe_strpush(&o.include_dirs, s + 2);
    else if (s[0] == '-' && (s[1] == 'D' || s[1] == 'U') && s[2]) {
      fe_strpush(&o.cli_macros, s[1] == 'D' ? "D" : "U");
      fe_strpush(&o.cli_macros, s + 2);
    }
    else if (!strcmp(s, "-include") && i + 1 < argc)
      fe_strpush(&o.forced_includes, argv[++i]);
    else if (!strcmp(s, "--embed-dir") && i + 1 < argc)
      fe_strpush(&o.embed_dirs, argv[++i]);
    else if (!strcmp(s, "-pedantic-errors"))
      o.pedantic_errors = true;
    else if (!strcmp(s, "-ffreestanding"))
      o.hosted = false;
    else if (!strcmp(s, "-fshort-wchar"))
      o.short_wchar = true;
    else if (!strcmp(s, "-std=gnu11")) {
      o.c23 = false;
      fe_strpush(&o.defines, "__STDC_VERSION__=201112L");
    } else if (!strcmp(s, "-std=c23"))
      o.gnu = false;
    else if (!strcmp(s, "-std=gnu23"))
      o.gnu = true;
    else if ((s[0] != '-' || !strcmp(s, "-")) && !in)
      in = s;
    else {
      fprintf(stderr, "unsupported PP probe argument: %s\n", s);
      return 2;
    }
  }
  if (!in) {
    fputs("no input\n", stderr);
    return 2;
  }
  char *data = fe_read(in);
  Tokens ts = raw ? fe_lex(in, data) : fe_pp(in, data, &o);
  if (deps) {
    for (size_t i = 0; i < o.dependencies.len; ++i)
      puts(o.dependencies.data[i]);
  } else if (token_state) {
    for(size_t i=0;i<ts.len;i++){
      Tok t=ts.data[i];
      printf("%u %u %u %u %u %u %u %u %u %u %u %u %u %s\n%s\n%s\n",t.kind,t.pack,t.x64_isa,
        t.spaced,t.source_start,t.system_header,t.has_spelling,fe_token_hash(&t),t.loc.line,t.loc.column,
        t.expansion_kind,fe_token_expansion_line(&t),fe_token_expansion_column(&t),
        t.loc.path?t.loc.path:"",t.text,fe_spelling(t));
    }
  } else if (o.dump_macros)
    fe_dump_macros(stdout);
  else if (tokens) {
    for (size_t i = 0; i < ts.len; ++i) {
      Tok t = ts.data[i];
      if (t.kind != T_EOF && t.kind != T_NL)
        puts(t.text);
    }
  } else
    fe_print_tokens(stdout, &ts);
  return ferror(stdout) || fe_semantic_failed() ? 1 : 0;
}
