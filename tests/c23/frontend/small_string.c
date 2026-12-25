#include "small_string.h"
#define CHECK(c) do { if (!(c)) return __LINE__; } while(0)
int main(int argc,char **argv) {
  SmallString s={0},copy={0},moved={0};
  if(argc>1) {
    if(argv[1][0]=='r') ss_reserve(&s,SIZE_MAX);
    else { ss_append(&s,"x",1); ss_append(&s,"x",SIZE_MAX); }
    return 99;
  }
  CHECK(sizeof s==3*sizeof(size_t));
  CHECK(ss_size(&s)==0 && !*ss_data(&s));
  char raw[SS_INLINE+1];
  memset(raw,'q',sizeof raw);
  ss_append(&s,raw,SS_INLINE);
  CHECK(!ss_long(&s) && ss_size(&s)==SS_INLINE && ss_data(&s)[SS_INLINE]==0);
  SmallString short_copy=s;
  CHECK(ss_data(&short_copy)!=ss_data(&s));
  ss_append(&s,"z",1);
  CHECK(ss_long(&s) && ss_size(&s)==SS_INLINE+1 && ss_data(&s)[SS_INLINE]=='z');
  CHECK(ss_size(&short_copy)==SS_INLINE && ss_data(&short_copy)[SS_INLINE]==0);
  ss_copy(&copy,&s);
  CHECK(ss_long(&copy) && ss_data(&copy)!=ss_data(&s) && !strcmp(ss_data(&copy),ss_data(&s)));
  ss_reserve(&s,1024); CHECK(ss_capacity(&s)>=1024 && !strcmp(ss_data(&s),ss_data(&copy)));
  ss_move(&moved,&s);
  CHECK(!ss_long(&s)&&!ss_size(&s)&&!strcmp(ss_data(&moved),ss_data(&copy)));
  const char *before=ss_data(&moved);
  char *escaped=ss_take(&moved);
  CHECK(before==escaped&&!ss_size(&moved)); free(escaped);
  escaped=ss_take(&short_copy);
  CHECK(strlen(escaped)==SS_INLINE && !ss_size(&short_copy)); free(escaped);
  ss_clear(&copy); ss_clear(&copy);
  const char binary[]={'a',0,'b'};
  ss_append(&s,binary,sizeof binary);
  CHECK(ss_size(&s)==3 && !memcmp(ss_data(&s),binary,3) && ss_data(&s)[3]==0);
  ss_clear(&s); ss_clear(&moved);
  return 0;
}
