/* Standalone translation phase regression, using the original AIR token API. */
#include "fe.h"
#include <assert.h>
#include <string.h>
int main(void) {
  Tokens t=fe_lex("a.c", "\xef\xbb\xbf#def\\\r\nine Z(x) x/**/+ 0xDE+1\r\nα 1'000 u8'X' L\"a\\\"b\" %:%: <<= ... // foo\\\nbar\n");
  const char *want[]={"#","define","Z","(","x",")","x","+","0xDE+1","\n","α","1'000","u8'X'","L\"a\\\"b\"","%:%:","<<=","...","\n",""};
  assert(t.len==sizeof want/sizeof *want);
  for(size_t i=0;i<t.len;i++)assert(!strcmp(want[i],t.data[i].text));
  assert(t.data[2].loc.line==2 && t.data[2].loc.column==5);
  assert(!t.data[3].spaced && t.data[7].spaced);
  assert(t.data[12].kind==T_CHARACTER && t.data[13].kind==T_STRING);
  assert(t.data[17].loc.line==4);
  t=fe_lex("inactive.c", "#if 0\nL\"abc\ndef\"\n#endif\nint ok;\n");
  assert(t.len>11 && t.data[4].kind==T_IDENT && !strcmp(t.data[4].text,"L"));
  assert(t.data[5].kind==T_PUNCT && !strcmp(t.data[5].text,"\""));
  assert(t.data[t.len-1].kind==T_EOF);
  t=fe_lex("unicode.c", "\\u03a9 Ω 가 q́");
  assert(t.data[0].kind==T_IDENT && t.data[1].kind==T_IDENT);
  assert(!strcmp(t.data[0].text,t.data[1].text));
  assert(!strcmp(fe_spelling(t.data[0]),"\\u03a9"));
  assert(!strcmp(fe_spelling(t.data[1]),"Ω"));
  /* Two different-length escapes plus raw UTF-8 share one semantic name.
     Access the original spelling after the token has been copied. */
  t=fe_lex("mixed.c", "q\\u03a9µ\\U00010400z qΩµ𐐀z");
  Tok copied=t.data[0];
  assert(!strcmp(copied.text,"qΩµ𐐀z"));
  assert(!strcmp(copied.text,t.data[1].text));
  assert(!strcmp(fe_spelling(copied),"q\\u03a9µ\\U00010400z"));
  assert(!strcmp(fe_spelling(t.data[1]),"qΩµ𐐀z"));
}
