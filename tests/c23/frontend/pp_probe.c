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
int main(int argc, char **argv) {
  if(argc==2 && !strcmp(argv[1],"--arena-check"))return arena_probe();
  FeOptions o = {.c23 = true, .hosted = true, .gnu = true};
  const char *in = NULL;
  bool tokens = false, raw = false, deps = false;
  fe_strpush(&o.defines, "__AIRCC__=1");
  for (int i = 1; i < argc; ++i) {
    const char *s = argv[i];
    if (!strcmp(s, "--deps"))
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
