#include "air/lex_class_span.h"
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) abort(); } while (0)

static unsigned basic(unsigned c) {
  return c=='_'||(c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z');
}

int main(void) {
  enum { BASIC=1, C_DOLLAR=2, HC_AT_HIGH=4 };
  unsigned char table[256]={0};
  for(unsigned c=0;c<256;c++)
    table[c]=(basic(c)?BASIC:0)|(c=='$'?C_DOLLAR:0)|(c=='@'||c>=128?HC_AT_HIGH:0);
  /* A rejecting byte is never consumed, and no bytes after a sentinel
     are readable in the NUL test. An unterminated valid span is also legal
     when its real length is supplied. */
  CHECK(!air_lex_class_end(NULL,0,NULL,7,NULL));
  for(size_t prefix=0;prefix<24;prefix++){
    unsigned char *p=malloc(prefix+2);
    CHECK(p);
    memset(p,'a',prefix);
    for(unsigned byte=0;byte<256;byte++){
      p[prefix]=(unsigned char)byte;
      p[prefix+1]=0;
      for(unsigned mask=BASIC;mask<8;mask++){
        unsigned n=(unsigned)(byte && (table[byte]&mask));
        size_t scanned=(mask&BASIC)?prefix+n:(!prefix?n:0);
        CHECK(air_lex_class_end(p,prefix+1,table,mask,NULL)==p+scanned);
        CHECK(air_lex_class_end(p,AIR_LEX_TO_NUL,table,mask,NULL)==p+scanned);
        unsigned char dst[25];
        memset(dst,0x55,sizeof dst);
        CHECK(air_lex_class_end(p,144,table,mask,dst)==p+scanned);
        CHECK(!memcmp(p,dst,scanned)&&dst[scanned]==0x55);
        CHECK(air_lex_class_end(p,prefix,table,mask,NULL)==p+((mask&BASIC)?prefix:0));
      }
    }
    free(p);
  }
  unsigned char *edge=malloc(143);
  CHECK(edge);
  memset(edge,'a',143);
  CHECK(air_lex_class_end(edge,143,table,BASIC,NULL)==edge+143);
  edge[142]=0;
  table[0]=255; /* The sentinel must still stop even if a table is misconfigured. */
  CHECK(air_lex_class_end(edge,AIR_LEX_TO_NUL,table,BASIC,NULL)==edge+142);
  free(edge);
  return 0;
}
