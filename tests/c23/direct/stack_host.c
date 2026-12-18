#include <stdint.h>
typedef unsigned long W;
typedef W (*Check)(unsigned char *,W,W,W,W,W,W,W,W,W);
extern W probe(W,Check);
static W check(unsigned char *p,W a,W b,W c,W d,W e,W f,W g,W h,W i) {
  p[8190]=23;
  return ((uintptr_t)p&255) || p[0]!=0xee || i!=9 || a+b+c+d+e+f+g+h+i!=45;
}
int main(void){for(int i=0;i<4096;i++)if(probe(8191+(i%31),check))return 1;return 0;}
