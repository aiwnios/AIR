#include "case.h"
int main(void){
  struct Big b={8,5,85};
  struct Mixed m={2.25,2};
  struct Small s={1,66};
  struct FloatTail t=ftail((struct FloatTail){192, 41, -1.5f});
  struct Packed p=packed((struct Packed){93, 161}, 500);
  b=big(b,3);m=mix(m,3);s=small(s);
  return !(b.a==11&&b.b==14&&b.c==85&&m.q==5.25&&m.j==-1&&s.a==-3&&s.b==76&&t.tag==201&&t.reserved==41&&t.value==-3.0f&&p.a==90&&p.b==661);
}
