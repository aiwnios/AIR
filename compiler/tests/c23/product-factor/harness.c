#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef unsigned long W;
extern W plus3(W,W,W), minus3(W,W,W), weighted6(W,W,W,W,W,W);
extern W widened(unsigned,unsigned,unsigned), unrelated(W,W,W,W), shared(W,W,W);
extern W literal(W,W), distinct_load(volatile W*,W,W);
extern unsigned narrow3(unsigned,unsigned,unsigned);
extern unsigned char sum8(unsigned char,unsigned char,unsigned char);
extern unsigned char diff8(unsigned char,unsigned char,unsigned char);
static W next(uint64_t *s) {
  *s^=*s<<13; *s^=*s>>7; *s^=*s<<17;
  return (W)*s;
}
int main(void) {
  uint64_t seed=UINT64_C(0xb2d42c7751074c05);
  for(unsigned x=0;x<256;x++) for(unsigned a=0;a<256;a++) for(unsigned b=0;b<256;b++)
    if(sum8(x,a,b)!=(unsigned char)(x*(a+b)) ||
       diff8(x,a,b)!=(unsigned char)(x*(a-b)) ||
       (unsigned char)plus3(x,a,b)!=(unsigned char)(x*(a+b)) ||
       (unsigned char)narrow3(x,a,b)!=(unsigned char)(x*(a-b))) return 1;
  for(unsigned i=0;i<131072;i++) {
    W x=next(&seed), a=next(&seed), b=next(&seed), c=next(&seed), d=next(&seed), e=next(&seed);
    W l=x*a,r=x*b; volatile W src=x;
    if(plus3(x,a,b)!=l+r || minus3(x,a,b)!=l-r ||
       weighted6(x,a,b,c,d,e)!=l-r+c*x-d*x+e*x ||
       narrow3(x,a,b)!=(unsigned)(l-r) ||
       widened(x,a,b)!=(W)(unsigned)l+(W)(unsigned)r ||
       unrelated(x,a,c,b)!=l-c*b || shared(x,a,b)!=((l-r)^(l+1)) ||
       literal(x,a)!=l+x*9 || distinct_load(&src,a,b)!=l-r) return 2;
  }
  puts("256^3 byte triples (4 sum/difference checks) and 131072 full-width tuples (9 checks each) passed");
}
