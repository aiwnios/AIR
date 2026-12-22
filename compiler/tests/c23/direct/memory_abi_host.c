#include "memory_abi_shared.h"
int main(void){
 struct Big a={2.25,44,{9}}, b=fbig(1,2,3,4,5,6,7,a,3.75), c=fbig(2,3,4,5,6,7,8,(struct Big){1.,9,{0}},0.);
 struct Wire x={7,1234567}, y=fwire(x,(struct Wire){3,2222},-6789);
 struct Aligned t=falign(1,2,3,4,5,6,7,(struct Aligned){3,5,{7}},17);
 return a.c[39] || b.a!=6. || b.b!=72 || b.c[0]!=9 || b.c[39]!=1 || c.c[38]!=1 ||
        y.tag!=10 || y.data!=1230000 || t.a!=31 || t.b!=22 || t.c[0]!=7 || t.c[39]!=1;
}
